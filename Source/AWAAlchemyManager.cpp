#include "AWAAlchemyManager.h"

#include <chrono>
#include <memory>
#include <mutex>
#include <string>
#include <typeinfo>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "AWAAbilityManager.h"
#include "AWACombatManager.h"
#include "AWACombatUtils.h"
#include "AWAConfigUtils.h"
#include "AWAFormUtils.h"
#include "AWAMagicManager.h"
#include "AWANotificationManager.h"
#include "AWAReloadGate.h"
#include "AWASchedulerManager.h"
#include "AWASerializationUtils.h"
#include "RE/P/PlayerCharacter.h"
#include "RE/Skyrim.h"
#include "SKSE/SKSE.h"

// wingdi.h (via DirectXTK) redefines GetObject -> GetObjectW, breaking InventoryEntryData::GetObject()
#ifdef GetObject
    #undef GetObject
#endif

namespace logger = SKSE::log;

namespace AlchemyManager {
    // Forward-declared here (internal helper, not public API) so DrinkPotionHook::thunk can call it;
    // defined further down.
    void HandleDrinkPotion(RE::Actor* actor, RE::AlchemyItem* potion);
}

namespace {

    std::vector<AlchemyManager::DrinkPotionListener> listeners;
    std::vector<AlchemyManager::DrinkPotionListener> earlyListeners;

    void Dispatch(const AlchemyManager::DrinkPotionEvent& event) {
        ReloadGate::Dispatch gate;

        if (!gate) {
            return;
        }

        for (auto& listener : earlyListeners) {
            listener(event);
        }

        for (auto& listener : listeners) {
            listener(event);
        }
    }

    // Skyrim has no vanilla event for "an actor drank a potion" (Adrenaline/Toxicity's old AVG setup
    // worked around it by injecting a Magic Effect into every potion), so detecting it means hooking
    // RE::Actor::DrinkPotion directly. It's a virtual function, hooked via vtable swap: our thunk ALWAYS
    // calls the original first and never changes its result or arguments, which keeps it compatible with
    // other mods doing the same (each hook chains to whatever was there before).
    //
    // VTABLE_INDEX 0x10F (271) comes from Actor.h's per-virtual vtable slot annotation
    // (SKYRIM_REL_VR_VIRTUAL bool DrinkPotion(AlchemyItem*, ExtraDataList*); // 10F). If the hook never
    // fires or potion use crashes, re-verify this index and the VTABLE[0] choice (Actor has several
    // vtables; [0] is the conventional main one) against your CommonLibSSE-NG build.

    template <class T>
    struct DrinkPotionHook {
        static bool thunk(RE::Actor* actor, RE::AlchemyItem* item, RE::ExtraDataList* extraList) {
            bool result = func(actor, item, extraList);

            if (result && actor && item) {
                AlchemyManager::HandleDrinkPotion(actor, item);
            }

            return result;
        }

        static inline REL::Relocation<decltype(thunk)> func;

        static constexpr std::size_t VTABLE_INDEX = 0x10F;  // DrinkPotion, confirmed against Actor.h

        static void Install() {
            REL::Relocation<std::uintptr_t> vtbl{T::VTABLE[0]};
            func = vtbl.write_vfunc(VTABLE_INDEX, thunk);

            logger::info("DrinkPotion hook installed on {} (vtable index {:#x})", typeid(T).name(), VTABLE_INDEX);
        }
    };

    // magnitude/duration: the AVERAGE over the effects whose value is > 0 (0 if none). ValueManager's
    // DrinkPotion Rule= expressions never see individual effects, only this pair (plus the gold value).
    void ExtractPotionValues(RE::AlchemyItem* potion, float& outMagnitude, float& outDuration) {
        float magSum = 0.0f, durSum = 0.0f;
        int magCount = 0, durCount = 0;

        for (auto& effect : potion->effects) {
            if (!effect) continue;

            if (effect->effectItem.magnitude > 0.0f) {
                magSum += effect->effectItem.magnitude;
                magCount++;
            }
            if (effect->effectItem.duration > 0) {
                durSum += static_cast<float>(effect->effectItem.duration);
                durCount++;
            }
        }

        outMagnitude = magCount ? magSum / magCount : 0.0f;
        outDuration = durCount ? durSum / durCount : 0.0f;
    }

    //----------------------------------------
    // Poison: apply / auto-apply
    //----------------------------------------

    // Guards all runtime state below plus poisonedThrottle: the DrinkPotion hook, combat/magic listeners,
    // message box callbacks and Save/Load can run on different threads. Recursive because
    // HandleAutoApply calls code that locks again.
    std::recursive_mutex stateMutex;

    // true = last hit was thrown with the left-hand weapon
    std::unordered_map<RE::FormID, bool> lastAttackHand;

    // Remembered AskOnce decision per poison family (the head ability's .ini section name):
    // true = keep auto-applying, false = keep skipping. Persisted (AlchemyManager::Save/Load).
    std::unordered_map<std::string, bool> askOnceDecisions;

    // Poison families with a Yes/No prompt open and unanswered: stops a second hit before the player
    // answers from queueing a duplicate message box (which used to delay the poison until the third hit,
    // since the first answer was only recorded after a SECOND box had been queued).
    std::unordered_set<std::string> pendingAskOnce;

    // Name of the last poison family whose AutoApply conditions matched a hit. When a DIFFERENT one
    // matches next, the previous one's askOnceDecisions/pendingAskOnce entries are cleared, so a declined
    // "No" only holds while you keep fighting that poison's target type. Not persisted.
    std::string lastAutoApplyAbility;

    // Poison abilities where the player declined the "last one in inventory" prompt (see
    // HandleAutoApply) while owning exactly 1. Cleared once the owned count is anything else, so
    // declining only suppresses the prompt while it's genuinely still the last one. Not persisted.
    std::unordered_set<std::string> lastOneDeclined;

    // ApplyDose is a NumericValue (literal or "Global:Name"), already resolved in
    // AbilityManager::InstallAbilities(): just read it back.
    std::uint32_t ResolvePoisonDose(const AbilityInputConfig& ability) {
        return static_cast<std::uint32_t>(std::max(0.0f, ConfigUtils::GetNumericValue(ability.applyDose)));
    }

    RE::AlchemyItem* ResolvePoisonForm(const AbilityInputConfig& ability) {
        auto* form = FormUtils::ResolveForm(ability);

        return form ? form->As<RE::AlchemyItem>() : nullptr;
    }

    bool HasWeaponEquipped(RE::InventoryEntryData* entry) {
        return entry && entry->GetObject() && entry->GetObject()->As<RE::TESObjectWEAP>();
    }

    void ApplyToHand(RE::Actor* actor, RE::AlchemyItem* poison, bool isLeftHand, std::uint32_t dose,
                     const std::string& abilityName, bool consumeFromInventory) {
        auto* entry = actor->GetEquippedEntryData(isLeftHand);
        if (!HasWeaponEquipped(entry)) {
            logger::info("'{}': no weapon equipped in {} hand, nothing to poison", abilityName,
                         isLeftHand ? "left" : "right");
            return;
        }

        entry->PoisonObject(poison, dose);
        logger::info("'{}': applied to {} hand weapon ({} dose(s))", abilityName, isLeftHand ? "left" : "right", dose);

        if (actor == RE::PlayerCharacter::GetSingleton()) {
            AbilityManager::IncrementTrackUse(poison->GetFormID());
        }

        // Only consumed when the ability requires owning the poison (RequiresOwnership=true), mirroring
        // EnsureAvailable: RequiresOwnership=false abilities work without carrying (or losing) an item.
        // Always removed from the PLAYER's inventory: AutoApply only fires on the player's own hits (see
        // OnCombatHit), so this covers both call paths.
        if (consumeFromInventory) {
            if (auto* player = RE::PlayerCharacter::GetSingleton()) {
                // RemoveItem's overload set varies across CommonLibSSE-NG builds (some want a trailing
                // NiPoint3* drop location/rotation pair). If this stops compiling, check Actor.h.
                player->RemoveItem(poison, 1, RE::ITEM_REMOVE_REASON::kRemove, nullptr, nullptr);

                logger::info("'{}': consumed 1x '{}' from player inventory", abilityName, poison->GetName());
            }
        }
    }

    void ApplyAutoPoison(RE::Actor* actor, bool isLeftHand, const AbilityInputConfig& ability) {
        auto* poison = ResolvePoisonForm(ability);

        if (!poison) {
            return;
        }

        ApplyToHand(actor, poison, isLeftHand, ResolvePoisonDose(ability), ability.name, ability.requiresOwnership);
    }

    std::int32_t PoisonInventoryCount(const AbilityInputConfig& ability) {
        auto* player = RE::PlayerCharacter::GetSingleton();
        auto* poison = ResolvePoisonForm(ability);

        if (!player || !poison) {
            return 0;
        }

        return player->GetItemCount(poison);
    }

    // Runs Auto Apply for one hit: walks every Poison ability with AutoApply=true and applies (or
    // prompts for) the first whose conditions match. Only one poison auto-applies per hit.
    void HandleAutoApply(RE::Actor* attacker, bool usedLeftHand, RE::InventoryEntryData* usedEntry, RE::Actor* victim) {
        std::lock_guard lock(stateMutex);

        if (!HasWeaponEquipped(usedEntry) || usedEntry->IsPoisoned()) {
            return;
        }

        auto* victimBase = victim->GetActorBase();

        if (!victimBase) {
            return;
        }

        const auto& abilities = ConfigManager::GetAbilityInputs();

        // Rank-aware: an ability that is a RANK (index >= 1) of another's chain isn't a candidate on its own;
        // the chain's head is, and it picks the strongest eligible rank, like using the ability manually
        // (AbilityManager::ResolveRank). Otherwise, since ranks inherit AutoApply=/AutoApplyOnKeyword=,
        // every rank would be a separate candidate: the weakest owned would win and AskOnce would prompt
        // once per rank. An ability with no Rank= is a chain of one.
        std::unordered_set<std::string> rankMembers;

        for (const auto& candidate : abilities) {
            for (std::size_t i = 1; i < candidate.rankChain.size(); ++i) {
                rankMembers.insert(candidate.rankChain[i]->name);
            }
        }

        for (const auto& head : abilities) {
            if (head.type != AbilityType::Poison || rankMembers.contains(head.name)) continue;

            // RequiresOwnership= is decided by the chain's head (one rule for the whole family)
            const bool requiresOwnership = head.requiresOwnership;

            // Strongest -> weakest member eligible for THIS victim: poison, AutoApply on (own or inherited),
            // keyword matches, and owned when required. A rank that wrote AutoApply=false is skipped.
            const AbilityInputConfig* chosen = nullptr;
            std::int32_t ownedCount = 0;

            for (auto it = head.rankChain.rbegin(); it != head.rankChain.rend(); ++it) {
                const auto& member = **it;

                if (member.type != AbilityType::Poison || !member.autoApply) continue;
                if (member.resolvedAutoApplyKeywords.empty()) continue;

                bool keywordMatches = false;

                for (auto* keyword : member.resolvedAutoApplyKeywords) {
                    if (keyword && victimBase->HasKeyword(keyword)) {
                        keywordMatches = true;
                        break;
                    }
                }

                if (!keywordMatches) continue;

                const auto owned = requiresOwnership ? PoisonInventoryCount(member) : 0;

                if (requiresOwnership && owned <= 0) continue;

                chosen = &member;
                ownedCount = owned;
                break;
            }

            if (!chosen) continue;

            // The poison that would actually be applied, and the key AskOnce answers are remembered under
            // (one answer per family, whichever rank ends up being the strongest owned)
            const auto& ability = *chosen;
            const std::string& familyKey = head.name;

            // Matched a different poison than the last matching hit: reset the previous family's remembered
            // decision/pending prompt, so a declined "No" doesn't outlive the streak (see lastAutoApplyAbility).
            //
            if (lastAutoApplyAbility != familyKey) {
                if (!lastAutoApplyAbility.empty()) {
                    askOnceDecisions.erase(lastAutoApplyAbility);
                    pendingAskOnce.erase(lastAutoApplyAbility);
                }

                lastAutoApplyAbility = familyKey;
            }

            // Safeguard for the LAST unit: always asks first regardless of AutoApplyMode (even Automatic),
            // since silently burning the last poison is a worse default than one extra prompt. A "No" is
            // remembered separately from askOnceDecisions and only holds while the count stays at exactly 1.
            if (requiresOwnership) {
                if (ownedCount == 1) {
                    if (lastOneDeclined.contains(ability.name)) {
                        return;
                    }

                    AWANotification::NotificationManager::ShowLastPoisonPrompt(
                        ability.displayName,
                        [attackerID = attacker->GetFormID(), usedLeftHand, name = ability.name](bool accepted) {
                            std::lock_guard lock(stateMutex);

                            if (!accepted) {
                                lastOneDeclined.insert(name);
                                return;
                            }

                            auto* actor = RE::TESForm::LookupByID<RE::Actor>(attackerID);
                            auto* config = ConfigManager::GetAbilityInput(name);

                            if (actor && config) {
                                ApplyAutoPoison(actor, usedLeftHand, *config);
                            }
                        });

                    return;
                }

                lastOneDeclined.erase(ability.name);
            }

            switch (ability.autoApplyMode) {
                case AutoApplyMode::Automatic:
                    ApplyAutoPoison(attacker, usedLeftHand, ability);
                    break;

                case AutoApplyMode::AskOnce: {
                    auto it = askOnceDecisions.find(familyKey);

                    if (it != askOnceDecisions.end()) {
                        if (it->second) {
                            ApplyAutoPoison(attacker, usedLeftHand, ability);
                        }
                        break;
                    }

                    // Don't queue a second prompt for the same family while an earlier one is unanswered (ex: the
                    // player lands another hit first).
                    if (pendingAskOnce.contains(familyKey)) {
                        break;
                    }

                    pendingAskOnce.insert(familyKey);

                    AWANotification::NotificationManager::ShowPoisonApplyPrompt(
                        ability.displayName, [attackerID = attacker->GetFormID(), usedLeftHand, name = ability.name,
                                              familyKey](bool accepted) {
                            std::lock_guard lock(stateMutex);

                            askOnceDecisions[familyKey] = accepted;
                            pendingAskOnce.erase(familyKey);

                            // Apply right away too (not just remember the decision for the NEXT hit), same as
                            // AlwaysAsk below, re-fetching the entry since the one from the triggering hit may
                            // no longer be valid by the time the player answers.
                            if (!accepted) return;

                            auto* actor = RE::TESForm::LookupByID<RE::Actor>(attackerID);
                            auto* config = ConfigManager::GetAbilityInput(name);

                            if (actor && config) {
                                ApplyAutoPoison(actor, usedLeftHand, *config);
                            }
                        });
                    break;
                }

                case AutoApplyMode::AlwaysAsk:
                    AWANotification::NotificationManager::ShowPoisonApplyPrompt(
                        ability.displayName,
                        [attackerID = attacker->GetFormID(), usedLeftHand, name = ability.name](bool accepted) {
                            std::lock_guard lock(stateMutex);

                            if (!accepted) return;

                            auto* actor = RE::TESForm::LookupByID<RE::Actor>(attackerID);
                            auto* config = ConfigManager::GetAbilityInput(name);

                            if (actor && config) {
                                ApplyAutoPoison(actor, usedLeftHand, *config);
                            }
                        });
                    break;
            }

            return;
        }
    }

    void DispatchHitPoisonDamage(const CombatManager::CombatHitEvent& e);

    // Hit listener registered on CombatManager at Install(). Tracks which hand each actor last attacked
    // with (backs ApplyOn=Last) and runs Auto Apply for the player's own hits.
    void OnCombatHit(const CombatManager::CombatHitEvent& e) {
        DispatchHitPoisonDamage(e);

        if (!e.weaponHit || !e.attacker || !e.weapon) {
            return;
        }

        auto* right = e.attacker->GetEquippedEntryData(false);
        auto* left = e.attacker->GetEquippedEntryData(true);

        bool usedLeft = left && left->GetObject() == e.weapon;
        auto* usedEntry = usedLeft ? left : (right && right->GetObject() == e.weapon ? right : nullptr);

        if (!usedEntry) {
            return;
        }

        {
            std::lock_guard lock(stateMutex);
            lastAttackHand[e.attacker->GetFormID()] = usedLeft;
        }

        // Auto Apply is for the player's own poison usage (RequiresOwnership already gates it to poisons
        // the player carries), so it only reacts to the player's own hits.
        if (e.isPlayerAttacker && e.victim) {
            HandleAutoApply(e.attacker, usedLeft, usedEntry, e.victim);
        }
    }

    // ---- Poisoned: a poison's effect reaching an actor ----
    // MagicManager's MagicEffectApplyEvent only carries the EffectSetting, not the item it came from, so
    // the poison is found among the target's active effects: the one whose base effect matches and whose
    // source (ActiveEffect::spell) is an AlchemyItem flagged as poison. A poison with several effects fires
    // one MagicEffectApplyEvent per effect; the throttle below collapses them into one PoisonedEvent per
    // (victim, poison).
    std::vector<AlchemyManager::PoisonedListener> poisonedListeners;
    std::vector<AlchemyManager::PoisonDamageListener> poisonDamageListeners;

    // key = (victim FormID << 32) | poison FormID
    AWA::CombatUtils::EventThrottle<std::uint64_t> poisonedThrottle{std::chrono::milliseconds(500)};
    AWA::CombatUtils::EventThrottle<std::uint64_t> poisonDamageThrottle{std::chrono::milliseconds(500)};

    // Looks for the poison behind 'effect' on 'target'. Returns true if a poison was found (dispatched or
    // throttled as a duplicate), false if none of the target's active effects is a poison matching it.
    bool TryDispatchPoisoned(RE::Actor* target, RE::Actor* caster, RE::EffectSetting* effect) {
        auto* magicTarget = target->AsMagicTarget();
        auto* effects = magicTarget ? magicTarget->GetActiveEffectList() : nullptr;

        if (!effects) {
            return false;
        }

        for (auto* activeEffect : *effects) {
            if (!activeEffect || !activeEffect->effect || activeEffect->effect->baseEffect != effect) {
                continue;
            }

            auto* poison = activeEffect->spell ? activeEffect->spell->As<RE::AlchemyItem>() : nullptr;

            if (!poison || !poison->IsPoison()) {
                continue;
            }

            auto activeCaster = activeEffect->GetCasterActor();

            if (caster && activeCaster.get() != caster) {
                continue;
            }

            std::uint64_t key = (static_cast<std::uint64_t>(target->GetFormID()) << 32) | poison->GetFormID();

            bool shouldDispatch = false;

            {
                std::lock_guard lock(stateMutex);
                shouldDispatch = poisonedThrottle.ShouldDispatch(key);
            }

            if (!shouldDispatch) {
                return true;  // another effect of the same poison, already reported
            }

            AlchemyManager::PoisonedEvent poisoned;
            poisoned.victim = target;
            poisoned.attacker = caster;
            poisoned.poison = poison;
            ExtractPotionValues(poison, poisoned.magnitude, poisoned.duration);
            poisoned.goldValue = poison->GetGoldValue();

            logger::info("Poisoned: {:08X} by '{}' (magnitude={}, duration={}, value={})", target->GetFormID(),
                         poison->GetName(), poisoned.magnitude, poisoned.duration, poisoned.goldValue);

            if (ReloadGate::Dispatch gate; gate) {
                for (auto& listener : poisonedListeners) {
                    listener(poisoned);
                }
            }

            return true;
        }

        return false;
    }

    // Sum of magnitude * max(duration, 1) over the source's Health-damaging effects resisted by PoisonResist.
    // Returns false if the source has none (ex: a poison that only slows).
    bool ComputePoisonHealthDamage(const RE::MagicItem* source, float& outDamage,
                                   std::vector<AlchemyManager::PoisonEffectInfo>* outEffects = nullptr) {
        outDamage = 0.0f;

        bool found = false;

        for (auto* effect : source->effects) {
            auto* base = effect ? effect->baseEffect : nullptr;

            if (!base || base->data.resistVariable != RE::ActorValue::kPoisonResist) {
                continue;
            }

            if (!base->IsHostile() && !base->IsDetrimental()) {
                continue;
            }

            const auto archetype = base->GetArchetype();

            const bool damagesHealth = (archetype == RE::EffectArchetype::kValueModifier ||
                                        archetype == RE::EffectArchetype::kPeakValueModifier ||
                                        archetype == RE::EffectArchetype::kDualValueModifier) &&
                                       base->data.primaryAV == RE::ActorValue::kHealth;

            if (!damagesHealth) {
                continue;
            }

            found = true;

            const float magnitude = base->data.flags.all(RE::EffectSetting::EffectSettingData::Flag::kNoMagnitude)
                                        ? 0.0f
                                        : effect->effectItem.magnitude;

            const float duration = base->data.flags.all(RE::EffectSetting::EffectSettingData::Flag::kNoDuration)
                                       ? 0.0f
                                       : static_cast<float>(effect->effectItem.duration);

            outDamage += magnitude * (duration > 1.0f ? duration : 1.0f);

            if (outEffects) {
                outEffects->push_back({magnitude, duration});
            }
        }

        return found;
    }

    // Dispatches PoisonDamage once per (victim, source) within the throttle window, so the hit path and the
    // active-effect path never fire twice for the same poison.
    void DispatchPoisonDamageFor(RE::Actor* victim, RE::Actor* attacker, RE::MagicItem* source, float damage,
                                 const std::vector<AlchemyManager::PoisonEffectInfo>& effects) {
        std::uint64_t key = (static_cast<std::uint64_t>(victim->GetFormID()) << 32) | source->GetFormID();

        bool shouldDispatch = false;

        {
            std::lock_guard lock(stateMutex);
            shouldDispatch = poisonDamageThrottle.ShouldDispatch(key);
        }

        if (!shouldDispatch) {
            return;
        }

        AlchemyManager::PoisonDamageEvent event;
        event.victim = victim;
        event.attacker = attacker;
        event.source = source;
        event.healthDamage = damage;
        event.effects = effects;

        logger::info("PoisonDamage: {:08X} by '{}' (healthDamage={}, effects={})", victim->GetFormID(),
                     source->GetName(), damage, effects.size());

        if (ReloadGate::Dispatch gate; gate) {
            for (auto& listener : poisonDamageListeners) {
                listener(event);
            }
        }
    }

    // Same lookup as TryDispatchPoisoned, but accepts any MagicItem source (Spell included).
    bool TryDispatchPoisonDamage(RE::Actor* target, RE::Actor* caster, RE::EffectSetting* effect) {
        auto* magicTarget = target->AsMagicTarget();
        auto* effects = magicTarget ? magicTarget->GetActiveEffectList() : nullptr;

        if (!effects) {
            return false;
        }

        for (auto* activeEffect : *effects) {
            if (!activeEffect || !activeEffect->effect || activeEffect->effect->baseEffect != effect) {
                continue;
            }

            auto* source = activeEffect->spell;

            float damage = 0.0f;
            std::vector<AlchemyManager::PoisonEffectInfo> poisonEffects;

            if (!source || !ComputePoisonHealthDamage(source, damage, &poisonEffects)) {
                continue;
            }

            auto activeCaster = activeEffect->GetCasterActor();

            if (caster && activeCaster.get() != caster) {
                continue;
            }

            DispatchPoisonDamageFor(target, caster, source, damage, poisonEffects);

            return true;
        }

        return false;
    }

    // Poison delivered by a hit, read BEFORE the victim's resistance can cancel it: the poison on the attacker's
    // weapon, or the spell that hit. (The poison can already be gone from the weapon if that was its last dose; the
    // active-effect path below still covers it unless the victim resists it entirely.)
    void DispatchHitPoisonDamage(const CombatManager::CombatHitEvent& e) {
        if (poisonDamageListeners.empty() || !e.victim) {
            return;
        }

        RE::MagicItem* source = nullptr;

        if (e.spell) {
            source = e.spell;
        } else if (e.weaponHit && e.attacker && e.weapon) {
            auto* right = e.attacker->GetEquippedEntryData(false);
            auto* left = e.attacker->GetEquippedEntryData(true);

            auto* entry = (left && left->GetObject() == e.weapon)
                              ? left
                              : ((right && right->GetObject() == e.weapon) ? right : nullptr);

            if (entry && entry->extraLists) {
                for (auto* extra : *entry->extraLists) {
                    auto* poison = extra ? extra->GetByType<RE::ExtraPoison>() : nullptr;

                    if (poison && poison->poison) {
                        source = poison->poison;
                        break;
                    }
                }
            }
        }

        if (!source) {
            return;
        }

        float damage = 0.0f;
        std::vector<AlchemyManager::PoisonEffectInfo> effects;

        if (!ComputePoisonHealthDamage(source, damage, &effects)) {
            return;
        }

        DispatchPoisonDamageFor(e.victim, e.attacker, source, damage, effects);
    }

    bool TryDispatchAnyPoison(RE::Actor* target, RE::Actor* caster, RE::EffectSetting* effect) {
        bool found = false;

        if (!poisonedListeners.empty()) {
            found = TryDispatchPoisoned(target, caster, effect);
        }

        if (!poisonDamageListeners.empty()) {
            found = TryDispatchPoisonDamage(target, caster, effect) || found;
        }

        return found;
    }

    // The effect may not be in the target's active effect list yet when TESMagicEffectApplyEvent fires, so
    // when the first look fails for a hostile effect, one more look is taken a moment later (a Scheduler
    // task that removes itself after running once). Only FormIDs are captured: pointers could dangle.
    void ScheduleDeferredPoisonCheck(RE::FormID targetID, RE::FormID casterID, RE::FormID effectID) {
        auto taskID = std::make_shared<SchedulerManager::TaskID>(0);
        auto done = std::make_shared<bool>(false);

        *taskID = SchedulerManager::RegisterTask(
            "PoisonedDeferredCheck",
            [taskID, done, targetID, casterID, effectID]() {
                if (*done) {
                    return;
                }

                *done = true;

                SchedulerManager::UnregisterTask(*taskID);

                auto* target = RE::TESForm::LookupByID<RE::Actor>(targetID);
                auto* caster = casterID ? RE::TESForm::LookupByID<RE::Actor>(casterID) : nullptr;
                auto* effect = RE::TESForm::LookupByID<RE::EffectSetting>(effectID);

                if (!target || !effect) {
                    return;
                }

                if (!TryDispatchAnyPoison(target, caster, effect)) {
                    logger::debug("PoisonDebug: deferred check also found no poison for effect '{}' on {:08X}",
                                  effect->GetName(), targetID);
                }
            },
            std::chrono::milliseconds(250), false);
    }

    void OnMagicEffectApplyForPoison(const MagicManager::MagicEffectApplyEvent& event) {
        if ((poisonedListeners.empty() && poisonDamageListeners.empty()) || !event.target || !event.effect) {
            return;
        }

        if (TryDispatchAnyPoison(event.target, event.caster, event.effect)) {
            return;
        }

        if (!event.IsHostile()) {
            return;
        }

        // Diagnostics: what the listener saw and why no poison was found (debug level).
        logger::debug(
            "PoisonDebug: hostile effect '{}' applied to {:08X} (caster {:08X}) -- no poison source yet, "
            "checking again shortly",
            event.effect->GetName(), event.target->GetFormID(), event.caster ? event.caster->GetFormID() : 0);

        ScheduleDeferredPoisonCheck(event.target->GetFormID(), event.caster ? event.caster->GetFormID() : 0,
                                    event.effect->GetFormID());
    }

}  // namespace

namespace AlchemyManager {

    void HandleDrinkPotion(RE::Actor* actor, RE::AlchemyItem* potion) {
        float magnitude = 0.0f;
        float duration = 0.0f;

        ExtractPotionValues(potion, magnitude, duration);

        std::int32_t goldValue = potion->GetGoldValue();

        logger::info("DrinkPotion: actor {:08X} drank '{}' (magnitude={:.1f}, duration={:.1f}, value={})",
                     actor->GetFormID(), potion->GetName(), magnitude, duration, goldValue);

        DrinkPotionEvent event;
        event.actor = actor;
        event.potion = potion;
        event.magnitude = magnitude;
        event.duration = duration;
        event.goldValue = goldValue;

        Dispatch(event);
    }

    void RegisterListener(DrinkPotionListener listener) { listeners.push_back(std::move(listener)); }
    void RegisterEarlyListener(DrinkPotionListener listener) { earlyListeners.push_back(std::move(listener)); }

    void RegisterPoisonedListener(PoisonedListener listener) { poisonedListeners.push_back(std::move(listener)); }

    void RegisterPoisonDamageListener(PoisonDamageListener listener) {
        poisonDamageListeners.push_back(std::move(listener));
    }

    void Install() {
        static bool installed = false;

        if (installed) {
            logger::warn("Alchemy Manager already installed!");
            return;
        }

        installed = true;

        DrinkPotionHook<RE::PlayerCharacter>::Install();
        DrinkPotionHook<RE::Character>::Install();

        MagicManager::RegisterMagicEffectListener(OnMagicEffectApplyForPoison);

        CombatManager::RegisterListener(OnCombatHit);

        logger::info("Alchemy Manager installed");
    }

    void ApplyPoison(const AbilityInputConfig& ability, bool requiresOwnership) {
        auto* poison = ResolvePoisonForm(ability);

        if (!poison) {
            logger::error("'{}' is not an AlchemyItem, cannot apply as poison", ability.name);
            return;
        }

        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!player) return;

        if (requiresOwnership && player->GetItemCount(poison) <= 0) {
            logger::info("Player does not have '{}'", ability.name);
            AWANotification::NotificationManager::Show(AWANotification::Type::PotionNotOwned);
            return;
        }

        auto dose = ResolvePoisonDose(ability);

        switch (ability.applyOn) {
            case PoisonApplyTarget::LeftHand:
                ApplyToHand(player, poison, true, dose, ability.name, requiresOwnership);
                break;

            case PoisonApplyTarget::RightHand:
                ApplyToHand(player, poison, false, dose, ability.name, requiresOwnership);
                break;

            case PoisonApplyTarget::BothHands: {
                auto* left = player->GetEquippedEntryData(true);
                auto* right = player->GetEquippedEntryData(false);

                bool leftHasWeapon = HasWeaponEquipped(left);
                bool rightHasWeapon = HasWeaponEquipped(right);

                if (!leftHasWeapon && !rightHasWeapon) {
                    logger::info("'{}': BothHands requires a weapon in at least one hand", ability.name);
                    return;
                }

                // ApplyOn=BothHands but not actually dual-wielding: apply to whichever hand has the weapon
                // instead of losing the use.
                if (!leftHasWeapon || !rightHasWeapon) {
                    ApplyToHand(player, poison, leftHasWeapon, dose, ability.name, requiresOwnership);
                    break;
                }

                // Dual-wielding: two weapons get poisoned, so two units are consumed. Re-check with the real
                // amount needed (the earlier check only confirmed at least 1).
                if (requiresOwnership && player->GetItemCount(poison) < 2) {
                    logger::info(
                        "'{}': not enough '{}' for BothHands (needs 2, has {}) -- falling back to right hand only",
                        ability.name, ability.name, player->GetItemCount(poison));

                    AWANotification::NotificationManager::Show(AWANotification::Type::CannotApplyPoisonOnBothHands);

                    ApplyToHand(player, poison, false, dose, ability.name, requiresOwnership);
                    return;
                }

                ApplyToHand(player, poison, true, dose, ability.name, requiresOwnership);
                ApplyToHand(player, poison, false, dose, ability.name, requiresOwnership);
                break;
            }

            case PoisonApplyTarget::LastHand: {
                bool isLeft = false;
                bool recorded = false;

                {
                    std::lock_guard lock(stateMutex);

                    if (auto it = lastAttackHand.find(player->GetFormID()); it != lastAttackHand.end()) {
                        isLeft = it->second;
                        recorded = true;
                    }
                }

                if (!recorded) {
                    logger::info("'{}': no last-attack hand recorded yet, defaulting to right hand", ability.name);
                }

                ApplyToHand(player, poison, isLeft, dose, ability.name, requiresOwnership);
                break;
            }
        }
    }

    void Save(SKSE::SerializationInterface* serialization, std::uint32_t recordType, std::uint32_t version) {
        if (!serialization->OpenRecord(recordType, version)) {
            logger::error("Failed to open Poison record for save");
            return;
        }

        std::lock_guard lock(stateMutex);

        auto count = static_cast<std::uint32_t>(askOnceDecisions.size());
        SerializationUtils::Write(serialization, count);

        for (auto& [name, decision] : askOnceDecisions) {
            SerializationUtils::WriteString(serialization, name);
            SerializationUtils::Write(serialization, decision);
        }
    }

    void Load(SKSE::SerializationInterface* serialization, std::uint32_t) {
        std::lock_guard lock(stateMutex);

        std::uint32_t count = 0;

        if (!SerializationUtils::Read(serialization, count)) return;

        for (std::uint32_t i = 0; i < count; i++) {
            std::string name;
            bool decision = false;

            if (!SerializationUtils::ReadString(serialization, name)) return;
            if (!SerializationUtils::Read(serialization, decision)) return;

            askOnceDecisions[name] = decision;
        }
    }

    void ClearRuntimeState() {
        std::lock_guard lock(stateMutex);

        lastAttackHand.clear();
        askOnceDecisions.clear();
        pendingAskOnce.clear();
        lastAutoApplyAbility.clear();
        lastOneDeclined.clear();
        poisonedThrottle.Clear();
        poisonDamageThrottle.Clear();
    }

}