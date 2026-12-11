#include "AWAConditionsManager.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#include "AWACombatManager.h"
#include "AWAConfigLog.h"
#include "AWAConfigManager.h"
#include "AWAConfigUtils.h"
#include "AWAMagicManager.h"
#include "AWASchedulerManager.h"
#include "AWASerializationUtils.h"
#include "AWASpellUtils.h"
#include "AWATriggerManager.h"
#include "RE/P/PlayerCharacter.h"
#include "RE/U/UI.h"
#include "SKSE/SKSE.h"

namespace logger = SKSE::log;

namespace {

    //=========================================================
    // Resolved (runtime) data, built once in LoadConditions()
    // from ConfigManager::GetConditions()
    //=========================================================

    struct ResolvedStackEffect {
        SpellUtils::ResolvedEffect effect;
        std::uint32_t stacks = 1;

        // false: tier effect, active while stacks >= 'stacks'.
        // true: one-shot burst: the Spell is cast when stacks CROSS 'stacks' going up, then the
        // Condition ends (stacks back to 0).
        bool reset = false;
    };

    // StackDamageTaken=: from 'stacks' stacks on, the holder takes 'percent' % more damage of 'type' to 'av'.
    struct ResolvedStackDamageTaken {
        std::uint32_t stacks = 1;
        ImmunityManager::DamageType type = ImmunityManager::DamageType::Unknown;
        RE::ActorValue av = RE::ActorValue::kNone;
        NumericValue percent;
    };

    // InterruptActions= bits.
    constexpr std::uint32_t kInterruptPowerAttack = 1u << 0;
    constexpr std::uint32_t kInterruptBowDraw = 1u << 1;
    constexpr std::uint32_t kInterruptCast = 1u << 2;

    enum class OpposeMode { Duel, Subtract };

    // Another Condition (index into 'conditions') this one excludes, and the mode the duel is fought in when THIS
    // Condition is the one being applied.
    struct OpposedRef {
        std::size_t other = 0;
        OpposeMode mode = OpposeMode::Duel;
    };

    struct ResolvedCondition {
        std::string name;

        OpposeMode opposeMode = OpposeMode::Duel;
        std::vector<OpposedRef> opposed;

        // NumericValue (not a baked float) so a Global (Duration=Global:X) is re-read live.
        // Duration is the length of ONE stack, in seconds.
        NumericValue duration;
        NumericValue maxStacks;

        // PreventsDetection=true: while active, the actor is blind (see ConditionsManager::IsBlind).
        bool preventsDetection = false;

        // ResistValue=: the target's resistance that shortens each Apply (none = no resistance).
        RE::ActorValue resistAV = RE::ActorValue::kNone;

        // HoldWhile*=: the clock is frozen while every configured filter matches (see ConditionConfig::holdConditions).
        bool hasHold = false;
        TriggerManager::ActorFilter holdHolder;
        TriggerManager::ActorFilter holdSource;

        // InterruptActions=: bitmask of InterruptAction values, and the minimum seconds between two interruptions.
        std::uint32_t interruptMask = 0;
        NumericValue interruptCooldown;

        std::vector<SpellUtils::ResolvedEffect> effects;
        std::vector<ResolvedStackEffect> stackEffects;
        std::vector<ResolvedStackDamageTaken> stackDamageTaken;
    };

    // Per actor, per Condition. 'remaining' is the one real number: stacks are DERIVED from it
    // (ceil(remaining / Duration), capped at MaxStacks) and cached in 'stacks' only to detect count
    // changes. stackEffectActive[i] tracks whether tier effect stackEffects[i] (reset=false only) is
    // currently added on the actor, so syncing only touches those that change.
    struct ConditionState {
        bool active = false;
        std::uint32_t stacks = 0;
        float remaining = 0.0f;

        // Who applied it (ConditionsManager::Apply 'applier'); runtime only, empty when unknown.
        RE::ObjectRefHandle applier;

        // Duration boost (Trigger ScaleEffectDuration=): the clock runs 1/durationScale as fast. Not saved: back to 1
        // after a load until the next Apply.
        float durationScale = 1.0f;

        std::vector<bool> stackEffectActive;
    };

    // Not thread-safe by design: every entry point is expected to run on the game's main thread
    // (Scheduler tick, event sinks, Papyrus/combat/magic listeners).
    // Guards conditions, conditionIndexByName and actorStates: the tick, the actor-unload sink, Trigger functions
    // (Apply/Remove/RemoveStacks), Serialization and ReloadConfig() (LoadConditions) can run on different threads.
    // Recursive because the public functions call each other and EndCondition/Apply notify listeners that may call
    // back in. Nothing else in the plugin registers a Condition listener today; if that changes, keep in mind this
    // lock is held while listeners run.
    std::recursive_mutex conditionsMutex;

    std::vector<ResolvedCondition> conditions;
    std::unordered_map<std::string, std::size_t> conditionIndexByName;
    std::unordered_map<RE::FormID, std::vector<ConditionState>> actorStates;
    std::vector<ConditionsManager::ConditionListener> listeners;

    // Actors under a Condition with PreventsDetection=true: formID -> how many such Conditions are active on it.
    // Deliberately NOT under conditionsMutex: the detection hook runs very often, from the AI, and must neither
    // wait for the Condition bookkeeping nor deadlock with it. blindActorCount lets the hook return at once when
    // nobody is blind (the normal case).
    std::mutex blindMutex;
    std::unordered_map<RE::FormID, std::uint32_t> blindActors;
    std::atomic<std::uint32_t> blindActorCount{0};

    // Called where a Condition becomes active / ends on an actor (Apply, EndCondition, load-restore).
    void TrackBlind(RE::Actor* actor, const ResolvedCondition& condition, bool active) {
        if (!actor || !condition.preventsDetection) {
            return;
        }

        std::lock_guard lock(blindMutex);

        const auto formID = actor->GetFormID();

        if (active) {
            ++blindActors[formID];
        } else if (auto it = blindActors.find(formID); it != blindActors.end()) {
            if (it->second <= 1) {
                blindActors.erase(it);
            } else {
                --it->second;
            }
        }

        blindActorCount = static_cast<std::uint32_t>(blindActors.size());
    }

    // The detection hook only stops a blind actor from NOTICING anyone: one that is already in a fight keeps its
    // combat target and carries on. So a blind actor is taken out of combat when the Condition lands (Apply) and
    // again on every tick (it may have been pulled back in by an ally, or hit). The player is never touched.
    void DropCombatIfBlind(RE::Actor* actor) {
        if (actor && !actor->IsPlayerRef() && !actor->IsDead() && actor->IsInCombat()) {
            actor->StopCombat();
        }
    }

    ConditionState& GetOrCreateState(RE::FormID formID, std::size_t index) {
        auto& perActor = actorStates[formID];

        if (perActor.size() < conditions.size()) {
            perActor.resize(conditions.size());
        }

        auto& state = perActor[index];

        if (state.stackEffectActive.size() != conditions[index].stackEffects.size()) {
            state.stackEffectActive.assign(conditions[index].stackEffects.size(), false);
        }

        return state;
    }

    ConditionState* FindState(RE::Actor* actor, std::size_t index) {
        if (!actor) {
            return nullptr;
        }

        auto it = actorStates.find(actor->GetFormID());

        if (it == actorStates.end() || index >= it->second.size()) {
            return nullptr;
        }

        return &it->second[index];
    }

    std::uint32_t MaxStacksOf(const ResolvedCondition& condition) {
        float value = ConfigUtils::GetNumericValue(condition.maxStacks);

        return value < 1.0f ? 1u : static_cast<std::uint32_t>(value);
    }

    // 1 stack = Duration seconds: with Duration=4, remaining in (0,4] is 1 stack, (4,8] is 2, etc.
    // The epsilon keeps float noise at an exact boundary (4.0000001) from counting as an extra stack.
    std::uint32_t StacksFromRemaining(float remaining, float perStack, std::uint32_t maxStacks) {
        if (remaining <= 0.0f || perStack <= 0.0f) {
            return 0;
        }

        const float raw = std::ceil(remaining / perStack - 0.0001f);
        const std::uint32_t stacks = raw < 1.0f ? 1u : static_cast<std::uint32_t>(raw);

        return (std::min)(stacks, maxStacks);
    }

    void Dispatch(const std::string& name, RE::Actor* actor, std::uint32_t oldStacks, std::uint32_t newStacks) {
        ConditionsManager::ConditionChangeEvent event;
        event.conditionName = name;
        event.actor = actor;
        event.oldStacks = oldStacks;
        event.newStacks = newStacks;

        for (const auto& listener : listeners) {
            listener(event);
        }
    }

    //=========================================================
    // Effects
    //=========================================================

    void ApplyBaseEffects(RE::Actor* actor, const ResolvedCondition& condition, bool apply) {
        for (const auto& effect : condition.effects) {
            SpellUtils::ApplyOrRemoveEffect(actor, effect, apply);
        }
    }

    // Brings tier effects (reset=false StackEffect=) in line with state.stacks: added when
    // stacks >= N, removed when they drop below it (or the Condition ends).
    void SyncTierEffects(RE::Actor* actor, const ResolvedCondition& condition, ConditionState& state) {
        for (std::size_t i = 0; i < condition.stackEffects.size() && i < state.stackEffectActive.size(); i++) {
            const auto& stackEffect = condition.stackEffects[i];

            if (stackEffect.reset) {
                continue;
            }

            const bool shouldBeActive = state.active && state.stacks >= stackEffect.stacks;

            if (shouldBeActive == state.stackEffectActive[i]) {
                continue;
            }

            SpellUtils::ApplyOrRemoveEffect(actor, stackEffect.effect, shouldBeActive);
            state.stackEffectActive[i] = shouldBeActive;
        }
    }

    // Ends the Condition: removes tier and base effects, clears the state and notifies listeners
    // (oldStacks -> 0). No-op on an inactive state.
    //
    void EndCondition(RE::Actor* actor, std::size_t index, ConditionState& state) {
        if (!state.active) {
            return;
        }

        const auto& condition = conditions[index];
        const std::uint32_t oldStacks = state.stacks;

        state.active = false;
        state.stacks = 0;
        state.remaining = 0.0f;
        state.applier = {};
        state.durationScale = 1.0f;

        SyncTierEffects(actor, condition, state);
        ApplyBaseEffects(actor, condition, false);
        TrackBlind(actor, condition, false);

        Dispatch(condition.name, actor, oldStacks, 0);
    }

    // Re-derives the stack count from state.remaining after the clock moved (tick/load): ends the
    // Condition if time ran out, otherwise syncs tier effects and notifies listeners if the count
    // changed.
    void RefreshStacks(RE::Actor* actor, std::size_t index, ConditionState& state) {
        if (!state.active) {
            return;
        }

        const auto& condition = conditions[index];
        const auto applierRef = state.applier.get();
        const MagicManager::ScopedEffectInflictor inflictorScope(applierRef ? applierRef->As<RE::Actor>() : nullptr);
        const float perStack = ConfigUtils::GetNumericValue(condition.duration);
        const std::uint32_t newStacks = StacksFromRemaining(state.remaining, perStack, MaxStacksOf(condition));

        if (newStacks == 0) {
            EndCondition(actor, index, state);
            return;
        }

        if (newStacks == state.stacks) {
            return;
        }

        const std::uint32_t oldStacks = state.stacks;

        state.stacks = newStacks;

        SyncTierEffects(actor, condition, state);

        Dispatch(condition.name, actor, oldStacks, newStacks);
    }

    // Ends every active Condition on every tracked actor (removing their effects) and drops all
    // state. Used before the Condition list is rebuilt: per-actor state is indexed by position, so
    // it can't survive a reload that reorders/removes Conditions.
    void EndAllConditions() {
        std::vector<RE::FormID> formIDs;
        formIDs.reserve(actorStates.size());

        for (const auto& entry : actorStates) {
            formIDs.push_back(entry.first);
        }

        for (const auto formID : formIDs) {
            auto* actor = RE::TESForm::LookupByID<RE::Actor>(formID);
            auto it = actorStates.find(formID);

            if (!actor || it == actorStates.end()) {
                continue;
            }

            // A reference, not the iterator: a listener notified by EndCondition may Apply() on
            // another actor, inserting into actorStates and invalidating iterators (references to
            // elements stay valid).
            auto& perActor = it->second;

            for (std::size_t i = 0; i < perActor.size() && i < conditions.size(); i++) {
                EndCondition(actor, i, perActor[i]);
            }
        }

        actorStates.clear();
    }

    // reset=true StackEffect= entries: fires the first one whose threshold was just crossed going up
    // (oldStacks < N <= stacks): casts the Spell once (actor on itself) and ends the Condition (the
    // stacks are spent). Returns true if one fired.
    //
    bool FireResetEffects(RE::Actor* actor, std::size_t index, ConditionState& state, std::uint32_t oldStacks) {
        const auto& condition = conditions[index];

        for (const auto& stackEffect : condition.stackEffects) {
            if (!stackEffect.reset) {
                continue;
            }

            if (!(oldStacks < stackEffect.stacks && state.stacks >= stackEffect.stacks)) {
                continue;
            }

            auto* spell = stackEffect.effect.form ? stackEffect.effect.form->As<RE::SpellItem>() : nullptr;

            if (!spell) {
                continue;
            }

            logger::debug("Condition '{}': stacks reached {}, firing '{}'", condition.name, stackEffect.stacks,
                          stackEffect.effect.label);

            SpellUtils::CastSpell(spell, actor, actor);

            EndCondition(actor, index, state);

            return true;
        }

        return false;
    }

    //=========================================================
    // Tick (1 second, paused while menus/dialogue are open)
    //=========================================================

    bool IsTimePaused() {
        auto* ui = RE::UI::GetSingleton();

        if (!ui) {
            return false;
        }

        if (ui->GameIsPaused()) {
            return true;
        }

        // Dialogue doesn't necessarily count as paused for GameIsPaused(), but the clock must stop in it.
        return ui->IsMenuOpen(RE::DialogueMenu::MENU_NAME);
    }

    // ---- InterruptActions= ----

    // When each actor was last interrupted (InterruptCooldown=). Runtime only.
    std::unordered_map<RE::FormID, std::chrono::steady_clock::time_point> lastInterruptTime;

    // The InterruptActions= bits the actor is carrying out right now.
    std::uint32_t DetectActions(RE::Actor* actor) {
        std::uint32_t found = 0;

        if (auto* state = actor->AsActorState()) {
            const auto attackState = state->GetAttackState();

            if (attackState == RE::ATTACK_STATE_ENUM::kBowDraw || attackState == RE::ATTACK_STATE_ENUM::kBowAttached ||
                attackState == RE::ATTACK_STATE_ENUM::kBowDrawn) {
                found |= kInterruptBowDraw;
            }

            // The wind-up and the swing of a melee attack; it is a power attack when the attack being played says so.
            if (attackState == RE::ATTACK_STATE_ENUM::kDraw || attackState == RE::ATTACK_STATE_ENUM::kSwing) {
                auto* highProcess = actor->GetHighProcess();

                if (highProcess && highProcess->attackData &&
                    highProcess->attackData->data.flags.all(RE::AttackData::AttackFlag::kPowerAttack)) {
                    found |= kInterruptPowerAttack;
                }
            }
        }

        for (const auto source : {RE::MagicSystem::CastingSource::kLeftHand, RE::MagicSystem::CastingSource::kRightHand,
                                  RE::MagicSystem::CastingSource::kOther}) {
            auto* caster = actor->GetMagicCaster(source);

            if (!caster) {
                continue;
            }

            const auto casterState = caster->state.get();

            if (casterState == RE::MagicCaster::State::kCharging || casterState == RE::MagicCaster::State::kCasting) {
                found |= kInterruptCast;
            }
        }

        return found;
    }

    // A visible stagger reaction (the graph's own stagger, at full magnitude).
    void StaggerActor(RE::Actor* actor) {
        actor->SetGraphVariableFloat("staggerMagnitude", 1.0f);
        actor->NotifyAnimationGraph("staggerStart");
    }

    // ~10 times a second: an actor holding a Condition with InterruptActions= that is carrying out one of them is
    // staggered (and its cast cancelled). Runs where the Conditions' own tick runs.
    void TickInterrupts() {
        std::lock_guard lock(conditionsMutex);

        if (actorStates.empty()) {
            return;
        }

        const auto now = std::chrono::steady_clock::now();

        for (auto& [formID, perActor] : actorStates) {
            std::uint32_t mask = 0;
            float cooldown = 0.0f;

            for (std::size_t i = 0; i < conditions.size() && i < perActor.size(); i++) {
                if (!perActor[i].active || conditions[i].interruptMask == 0) {
                    continue;
                }

                mask |= conditions[i].interruptMask;
                cooldown = (std::max)(cooldown, ConfigUtils::GetNumericValue(conditions[i].interruptCooldown));
            }

            if (mask == 0) {
                continue;
            }

            auto* actor = RE::TESForm::LookupByID<RE::Actor>(formID);

            if (!actor || actor->IsDead() || !actor->Is3DLoaded() || actor->IsStaggering()) {
                continue;
            }

            const std::uint32_t doing = DetectActions(actor) & mask;

            if (doing == 0) {
                continue;
            }

            if (const auto last = lastInterruptTime.find(formID); last != lastInterruptTime.end()) {
                if (std::chrono::duration<float>(now - last->second).count() < cooldown) {
                    continue;
                }
            }

            lastInterruptTime[formID] = now;

            if (doing & kInterruptCast) {
                actor->InterruptCast(false);
            }

            StaggerActor(actor);

            logger::debug("InterruptActions: staggered {:08X} (actions 0x{:X})", formID, doing);
        }
    }

    // HoldWhile*=: true while the Condition's clock must stay frozen on this actor (every configured filter matches).
    bool IsClockHeld(RE::Actor* actor, const ResolvedCondition& condition, const ConditionState& state) {
        if (!condition.hasHold) {
            return false;
        }

        if (condition.holdHolder && !TriggerManager::ActorMatchesFilter(actor, condition.holdHolder)) {
            return false;
        }

        if (condition.holdSource) {
            const auto applierRef = state.applier.get();
            auto* applier = applierRef ? applierRef->As<RE::Actor>() : nullptr;

            if (!applier || !TriggerManager::ActorMatchesFilter(applier, condition.holdSource)) {
                return false;
            }
        }

        return true;
    }

    void TickConditions() {
        std::lock_guard lock(conditionsMutex);

        if (IsTimePaused()) {
            return;
        }

        // Two passes on purpose: ending a Condition or dropping a stack notifies listeners, which may
        // Apply() something that inserts a new actor into actorStates and would invalidate this
        // iteration. Pass 1 only counts down and collects what needs attention; pass 2 acts on it.
        std::vector<std::pair<RE::FormID, std::size_t>> pending;

        // Actors that were blind this tick, to be taken out of any fight (see DropCombatIfBlind).
        std::vector<RE::FormID> blindToRelease;

        for (auto& [formID, perActor] : actorStates) {
            auto* actor = RE::TESForm::LookupByID<RE::Actor>(formID);

            if (!actor) {
                continue;
            }

            const bool dead = actor->IsDead();

            for (std::size_t i = 0; i < perActor.size() && i < conditions.size(); i++) {
                auto& state = perActor[i];

                if (!state.active) {
                    continue;
                }

                if (dead) {
                    pending.emplace_back(formID, i);
                    continue;
                }

                if (conditions[i].preventsDetection) {
                    blindToRelease.push_back(formID);
                }

                // HoldWhile*=: the clock is frozen, nothing changes this tick.
                if (IsClockHeld(actor, conditions[i], state)) {
                    continue;
                }

                state.remaining -= 1.0f / (std::max)(state.durationScale, 0.01f);

                const auto& condition = conditions[i];
                const float perStack = ConfigUtils::GetNumericValue(condition.duration);

                if (StacksFromRemaining(state.remaining, perStack, MaxStacksOf(condition)) != state.stacks) {
                    pending.emplace_back(formID, i);
                }
            }
        }

        for (const auto& [formID, index] : pending) {
            auto* actor = RE::TESForm::LookupByID<RE::Actor>(formID);
            auto it = actorStates.find(formID);

            if (!actor || it == actorStates.end() || index >= it->second.size()) {
                continue;
            }

            if (actor->IsDead()) {
                EndCondition(actor, index, it->second[index]);
            } else {
                RefreshStacks(actor, index, it->second[index]);
            }
        }

        for (const auto formID : blindToRelease) {
            auto* actor = RE::TESForm::LookupByID<RE::Actor>(formID);

            // Still blind after pass 2 (the Condition may just have ended).
            if (actor && ConditionsManager::IsBlind(actor)) {
                DropCombatIfBlind(actor);
            }
        }
    }

    // Same idea as ValueManager's sink, with one difference: Spell effects added via AddSpell live on
    // the actor reference and persist in ITS save data, so just dropping our state on unload would
    // leave an orphaned effect (ex: an NPC "burning" forever). So every active Condition is ended
    // first, THEN the state goes.
    class ObjectLoadedSink : public RE::BSTEventSink<RE::TESObjectLoadedEvent> {
    public:
        RE::BSEventNotifyControl ProcessEvent(const RE::TESObjectLoadedEvent* event,
                                              RE::BSTEventSource<RE::TESObjectLoadedEvent>*) override {
            std::lock_guard lock(conditionsMutex);

            if (!event || event->loaded) {
                return RE::BSEventNotifyControl::kContinue;
            }

            auto it = actorStates.find(event->formID);

            if (it == actorStates.end()) {
                return RE::BSEventNotifyControl::kContinue;
            }

            auto* player = RE::PlayerCharacter::GetSingleton();

            if (player && event->formID == player->GetFormID()) {
                return RE::BSEventNotifyControl::kContinue;
            }

            auto* actor = RE::TESForm::LookupByID<RE::Actor>(event->formID);

            if (actor) {
                auto& perActor = it->second;

                for (std::size_t i = 0; i < perActor.size(); i++) {
                    EndCondition(actor, i, perActor[i]);
                }
            } else {
                logger::warn("Actor {:08X} unloaded before its Conditions could be ended, effects may linger",
                             event->formID);
            }

            actorStates.erase(event->formID);

            return RE::BSEventNotifyControl::kContinue;
        }
    };

    ObjectLoadedSink g_objectLoadedSink;

}  // namespace

//=============================================================
// Public API
//=============================================================

namespace {
    // Resolves an incoming Apply() against the Conditions that oppose it (see ConditionConfig::opposes). Runs BEFORE
    // the Condition lands, so a loser never adds its effects (no flash, no "effect started" events for it).
    // Returns how many of the 'incomingStacks' still land: 0 = the Condition doesn't land at all.
    std::uint32_t ResolveOpposition(RE::Actor* actor, std::size_t index, std::uint32_t incomingStacks) {
        const auto& condition = conditions[index];

        if (condition.opposed.empty()) {
            return incomingStacks;
        }

        const float perStack = ConfigUtils::GetNumericValue(condition.duration);
        const std::uint32_t maxStacks = MaxStacksOf(condition);

        // What this Condition would have after the Apply (same arithmetic as Apply()).
        const auto* current = FindState(actor, index);
        const float currentRemaining = current && current->active ? current->remaining : 0.0f;

        const float projectedRemaining = (std::min)(currentRemaining + static_cast<float>(incomingStacks) * perStack,
                                                    static_cast<float>(maxStacks) * perStack);

        const std::uint32_t projected = StacksFromRemaining(projectedRemaining, perStack, maxStacks);

        std::uint32_t landing = incomingStacks;
        bool survives = true;

        for (const auto& ref : condition.opposed) {
            auto* otherState = FindState(actor, ref.other);

            if (!otherState || !otherState->active || otherState->stacks == 0) {
                continue;
            }

            const std::uint32_t theirs = otherState->stacks;

            logger::debug("Opposes: '{}' ({} stack(s) after this Apply) vs '{}' ({} stack(s)) on {:08X}, mode {}",
                          condition.name, projected, conditions[ref.other].name, theirs, actor->GetFormID(),
                          ref.mode == OpposeMode::Duel ? "Duel" : "Subtract");

            if (ref.mode == OpposeMode::Duel) {
                if (projected > theirs) {
                    EndCondition(actor, ref.other, *otherState);
                } else if (projected == theirs) {
                    EndCondition(actor, ref.other, *otherState);
                    survives = false;
                } else {
                    survives = false;
                }

                continue;
            }

            const std::uint32_t cancelled = (std::min)(projected, theirs);

            // Re-derives the other's stacks from its shorter clock and ends it if nothing is left.
            ConditionsManager::RemoveStacks(actor, conditions[ref.other].name, cancelled);

            landing = landing > cancelled ? landing - cancelled : 0;
        }

        return survives ? landing : 0;
    }
}

void ConditionsManager::RegisterListener(ConditionListener listener) {
    // Startup only (before the first tick/event), like every other manager's RegisterListener.
    listeners.push_back(std::move(listener));
}

void ConditionsManager::LoadConditions() {
    std::lock_guard lock(conditionsMutex);

    EndAllConditions();

    conditions.clear();
    conditionIndexByName.clear();

    for (auto& config : ConfigManager::GetMutableConditions()) {
        ResolvedCondition condition;
        condition.name = config.name;

        ConfigUtils::ResolveNumericValue(config.duration);
        ConfigUtils::ResolveNumericValue(config.maxStacks);

        condition.duration = config.duration;
        condition.maxStacks = config.maxStacks;
        condition.preventsDetection = config.preventsDetection;

        if (!config.resistValue.empty()) {
            std::string avName = config.resistValue;

            constexpr std::string_view prefix = "ActorValue:";

            if (avName.size() > prefix.size() && avName.compare(0, prefix.size(), prefix) == 0) {
                avName.erase(0, prefix.size());
                ConfigUtils::Trim(avName);
            }

            auto* avList = RE::ActorValueList::GetSingleton();
            const auto av = avList ? avList->LookupActorValueByName(avName.c_str()) : RE::ActorValue::kNone;

            if (av == RE::ActorValue::kNone) {
                ConfigLog::Get()->error("Condition '{}': ResistValue '{}' is not an ActorValue, ignoring it",
                                        config.name, config.resistValue);
            } else {
                condition.resistAV = av;
            }
        }

        {
            const auto hasAny = [](const TriggerActorConditions& c) {
                return !c.formGroups.empty() || !c.notFormNames.empty() || c.hasMinLevel ||
                       !c.skillLevelConditions.empty() || !c.vanillaValueConditions.empty() || c.shouldBeBlocking ||
                       c.shouldNotBeBlocking;
            };

            const bool wantsHolder = hasAny(config.holdConditions);
            const bool wantsSource = hasAny(config.holdSourceConditions);

            if (wantsHolder) {
                condition.holdHolder = TriggerManager::BuildActorFilter(
                    config.holdConditions, "Condition '" + config.name + "'", "HoldWhileTarget");
            }

            if (wantsSource) {
                condition.holdSource = TriggerManager::BuildActorFilter(
                    config.holdSourceConditions, "Condition '" + config.name + "'", "HoldWhileSource");
            }

            if ((wantsHolder && !condition.holdHolder) || (wantsSource && !condition.holdSource)) {
                ConfigLog::Get()->error("Condition '{}': HoldWhile*= failed to resolve, the clock will never be held",
                                        config.name);

                condition.holdHolder = nullptr;
                condition.holdSource = nullptr;
            } else {
                condition.hasHold = wantsHolder || wantsSource;
            }
        }

        for (const auto& actionName : config.interruptActions) {
            if (ConfigUtils::KeyEquals(actionName, "PowerAttack")) {
                condition.interruptMask |= kInterruptPowerAttack;
            } else if (ConfigUtils::KeyEquals(actionName, "BowDraw")) {
                condition.interruptMask |= kInterruptBowDraw;
            } else if (ConfigUtils::KeyEquals(actionName, "Cast")) {
                condition.interruptMask |= kInterruptCast;
            } else {
                ConfigLog::Get()->warn(
                    "Condition '{}': unknown InterruptActions value '{}' (PowerAttack, BowDraw, Cast)", config.name,
                    actionName);
            }
        }

        condition.interruptCooldown = config.interruptCooldown;
        ConfigUtils::ResolveNumericValue(condition.interruptCooldown);

        const std::string owner = "Condition '" + config.name + "'";

        bool hasPerkEffect = false;
        bool hasSpellEffect = false;

        for (const auto& rawName : config.effects) {
            SpellUtils::ResolvedEffect effect;

            if (!SpellUtils::ResolveEffect(rawName, owner, effect)) {
                continue;
            }

            if (effect.kind == SpellUtils::EffectKind::Perk) {
                hasPerkEffect = true;
            } else if (effect.kind == SpellUtils::EffectKind::Spell) {
                hasSpellEffect = true;
            }

            condition.effects.push_back(std::move(effect));
        }

        // Same heuristic as ValueManager: a Perk effect is only per-actor on NPCs if the CK Perk gates
        // itself on a HasSpell marker Spell that this same Condition adds.
        if (hasPerkEffect && !hasSpellEffect) {
            ConfigLog::Get()->warn(
                "{}: Effect= has a Perk but no Spell -- if that Perk is meant for NPCs, add a marker Spell= and a "
                "HasSpell condition on the Perk in the CK, or it stays active for every actor sharing the base",
                owner);
        }

        const std::uint32_t maxStacksNow = MaxStacksOf(condition);

        for (const auto& rawStackEffect : config.stackEffects) {
            ResolvedStackEffect stackEffect;
            stackEffect.stacks = rawStackEffect.stacks;
            stackEffect.reset = rawStackEffect.reset;

            if (!SpellUtils::ResolveEffect(rawStackEffect.effectRaw, owner, stackEffect.effect)) {
                continue;
            }

            if (stackEffect.reset && stackEffect.effect.kind != SpellUtils::EffectKind::Spell) {
                ConfigLog::Get()->error("{}: StackEffect '{}' with reset=true must be a Spell (it is cast once)", owner,
                                        rawStackEffect.effectRaw);
                continue;
            }

            if (stackEffect.stacks > maxStacksNow) {
                ConfigLog::Get()->warn(
                    "{}: StackEffect '{}' needs {} stack(s) but MaxStacks is {} -- it can never fire", owner,
                    rawStackEffect.effectRaw, stackEffect.stacks, maxStacksNow);
            }

            condition.stackEffects.push_back(std::move(stackEffect));
        }

        for (const auto& rawDamageTaken : config.stackDamageTaken) {
            ResolvedStackDamageTaken damageTaken;
            damageTaken.stacks = rawDamageTaken.stacks;
            damageTaken.percent = rawDamageTaken.percent;
            ConfigUtils::ResolveNumericValue(damageTaken.percent);

            struct TypeName {
                std::string_view name;
                ImmunityManager::DamageType type;
            };

            static constexpr TypeName typeNames[] = {
                {"Physical", ImmunityManager::DamageType::Physical}, {"Fire", ImmunityManager::DamageType::Fire},
                {"Frost", ImmunityManager::DamageType::Frost},       {"Shock", ImmunityManager::DamageType::Shock},
                {"Poison", ImmunityManager::DamageType::Poison},     {"Magic", ImmunityManager::DamageType::Magic},
            };

            const auto typeIt = std::find_if(std::begin(typeNames), std::end(typeNames), [&](const TypeName& entry) {
                return ConfigUtils::KeyEquals(rawDamageTaken.damageType, entry.name);
            });

            std::string avName = rawDamageTaken.actorValue;

            constexpr std::string_view avPrefix = "ActorValue:";

            if (avName.size() > avPrefix.size() && avName.compare(0, avPrefix.size(), avPrefix) == 0) {
                avName.erase(0, avPrefix.size());
                ConfigUtils::Trim(avName);
            }

            auto* avList = RE::ActorValueList::GetSingleton();
            const auto av = avList ? avList->LookupActorValueByName(avName.c_str()) : RE::ActorValue::kNone;

            if (typeIt == std::end(typeNames) || av == RE::ActorValue::kNone) {
                ConfigLog::Get()->error(
                    "{}: StackDamageTaken '{}, {}' has an unknown DamageType (Physical/Fire/Frost/Shock/Poison/Magic) "
                    "or ActorValue, ignoring it",
                    owner, rawDamageTaken.damageType, rawDamageTaken.actorValue);
                continue;
            }

            damageTaken.type = typeIt->type;
            damageTaken.av = av;

            condition.stackDamageTaken.push_back(std::move(damageTaken));
        }

        conditionIndexByName[condition.name] = conditions.size();

        ConfigLog::Get()->info("Condition '{}' resolved ({} effect(s), {} stack effect(s))", condition.name,
                               condition.effects.size(), condition.stackEffects.size());

        conditions.push_back(std::move(condition));
    }

    // Opposes=: second pass, once every Condition exists (one can oppose another declared later). Explicit
    // declarations first, then the mirrored ones, so a pair declared on both sides keeps each side's own mode.
    auto& configs = ConfigManager::GetMutableConditions();

    auto hasOpposed = [](const ResolvedCondition& condition, std::size_t other) {
        return std::any_of(condition.opposed.begin(), condition.opposed.end(),
                           [other](const OpposedRef& ref) { return ref.other == other; });
    };

    for (std::size_t i = 0; i < configs.size() && i < conditions.size(); i++) {
        auto& condition = conditions[i];

        std::string modeText = configs[i].opposeMode;

        std::transform(modeText.begin(), modeText.end(), modeText.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

        if (modeText == "subtract") {
            condition.opposeMode = OpposeMode::Subtract;
        } else if (!modeText.empty() && modeText != "duel") {
            ConfigLog::Get()->warn("Condition '{}': unknown OpposeMode '{}' (use Duel or Subtract), using Duel",
                                   condition.name, configs[i].opposeMode);
        }

        for (const auto& rawName : configs[i].opposes) {
            std::string name = rawName;

            if (name.size() > 10 && std::equal(name.begin(), name.begin() + 10, "Condition:", [](char a, char b) {
                    return std::tolower(a) == std::tolower(b);
                })) {
                name = name.substr(10);
            }

            auto found = conditionIndexByName.find(name);

            if (found == conditionIndexByName.end()) {
                ConfigLog::Get()->warn("Condition '{}': Opposes= '{}' doesn't exist, ignoring it", condition.name,
                                       rawName);
                continue;
            }

            if (found->second == i) {
                ConfigLog::Get()->warn("Condition '{}': Opposes= lists itself, ignoring it", condition.name);
                continue;
            }

            if (!hasOpposed(condition, found->second)) {
                condition.opposed.push_back({found->second, condition.opposeMode});
            }
        }
    }

    for (std::size_t i = 0; i < conditions.size(); i++) {
        const auto explicitRefs = conditions[i].opposed;

        for (const auto& ref : explicitRefs) {
            if (!hasOpposed(conditions[ref.other], i)) {
                conditions[ref.other].opposed.push_back({i, ref.mode});
            }
        }
    }
}

namespace {
    // The engine's per-pair detection calculation: (observer, subject) -> detection level, written through the
    // by-reference int (about -1000 = "not detected"). It is called from inside the function with Address Library
    // ID 41659 (SE) / 42742 (AE), at the CALL instruction +0x526 (SE) / +0x67B (AE). The stored level it produces is
    // what the AI reads to decide whether the observer notices the subject, which is why it is patched here and
    // not at RequestDetectionLevel (a query that only READS the result).
    using CalculateDetection_t = std::uint8_t*(RE::Actor*, RE::Actor*, std::int32_t&, std::uint8_t&, std::uint8_t&,
                                               std::uint32_t&, RE::NiPoint3&, float&, float&, float&);

    std::uintptr_t g_calculateDetectionOriginal = 0;

    std::uint8_t* CalculateDetection_Hook(RE::Actor* observer, RE::Actor* subject, std::int32_t& detectionValue,
                                          std::uint8_t& unk04, std::uint8_t& unk05, std::uint32_t& unk06,
                                          RE::NiPoint3& position, float& unk08, float& unk09, float& unk10) {
        if (ConditionsManager::IsBlind(observer)) {
            // Debug trace, throttled: the call runs for every observer/subject pair.
            static std::atomic<std::uint32_t> suppressed{0};

            if (suppressed.fetch_add(1, std::memory_order_relaxed) % 200 == 0) {
                logger::debug("Blind: detection by {:08X} suppressed ({} call(s) so far)", observer->GetFormID(),
                              suppressed.load(std::memory_order_relaxed));
            }

            detectionValue = -1000;

            return nullptr;
        }

        return reinterpret_cast<CalculateDetection_t*>(g_calculateDetectionOriginal)(
            observer, subject, detectionValue, unk04, unk05, unk06, position, unk08, unk09, unk10);
    }

    void InstallDetectionHook() {
        REL::Relocation<std::uintptr_t> target{RELOCATION_ID(41659, 42742), REL::VariantOffset(0x526, 0x67B, 0x0)};

        const auto address = target.address();

        // A CALL rel32 (E8) is expected there. If the game version moved it, patching would corrupt code: skip.
        if (*reinterpret_cast<const std::uint8_t*>(address) != 0xE8) {
            logger::error(
                "Blind: no CALL instruction at the detection call site ({:X}), the detection hook was NOT installed: "
                "PreventsDetection will only stop combat",
                address);
            return;
        }

        g_calculateDetectionOriginal =
            SKSE::GetTrampoline().write_call<5>(address, reinterpret_cast<std::uintptr_t>(&CalculateDetection_Hook));

        logger::info("Blind: detection hook installed");
    }
}

void ConditionsManager::Install() {
    std::lock_guard lock(conditionsMutex);

    static bool installed = false;

    if (installed) {
        logger::warn("Conditions Manager already installed!");
        return;
    }

    installed = true;

    SchedulerManager::RegisterTask("ConditionsManagerTick", TickConditions, std::chrono::seconds(1), true);
    SchedulerManager::RegisterTask("ConditionsInterruptTick", TickInterrupts, std::chrono::milliseconds(100), true);

    InstallDetectionHook();

    // Safety net next to the detection hook: a blind actor that still manages to enter combat or searching (ex: it
    // was hit, or the AI never went through the hooked call) is taken straight out of it.
    CombatManager::RegisterCombatStateListener([](const CombatManager::CombatStateEvent& event) {
        if (!event.actor || event.actor->IsPlayerRef() || !(event.enteredCombat || event.enteredSearching)) {
            return;
        }

        if (ConditionsManager::IsBlind(event.actor)) {
            event.actor->StopCombat();
        }
    });

    auto source = RE::ScriptEventSourceHolder::GetSingleton();

    if (source) {
        source->AddEventSink<RE::TESObjectLoadedEvent>(&g_objectLoadedSink);
    }

    logger::info("Conditions Manager installed");
}

namespace {
    // True when one of the Condition's spells carries an effect that a Trigger's IgnoreResistance= lifts for 'applier'.
    bool ConditionIgnoresResistance(const ResolvedCondition& condition, RE::Actor* applier) {
        if (!applier) {
            return false;
        }

        const auto spellIgnores = [applier](const SpellUtils::ResolvedEffect& effect) {
            auto* spell = effect.form ? effect.form->As<RE::SpellItem>() : nullptr;

            if (!spell) {
                return false;
            }

            for (const auto* effectItem : spell->effects) {
                if (effectItem && MagicManager::IgnoresResistance(effectItem->baseEffect, applier)) {
                    return true;
                }
            }

            return false;
        };

        for (const auto& effect : condition.effects) {
            if (spellIgnores(effect)) {
                return true;
            }
        }

        for (const auto& stackEffect : condition.stackEffects) {
            if (spellIgnores(stackEffect.effect)) {
                return true;
            }
        }

        return false;
    }

        // The largest scale any of the Condition's spell effects gets from 'applier' (1 = none).
    float ConditionEffectScale(const ResolvedCondition& condition, RE::Actor* applier,
                               MagicManager::EffectScaleKind kind) {
        if (!applier) {
            return 1.0f;
        }

        float best = 1.0f;

        const auto scanSpell = [&](const SpellUtils::ResolvedEffect& effect) {
            auto* spell = effect.form ? effect.form->As<RE::SpellItem>() : nullptr;

            if (!spell) {
                return;
            }

            for (const auto* effectItem : spell->effects) {
                if (effectItem && effectItem->baseEffect) {
                    best = (std::max)(best, MagicManager::GetEffectScale(kind, effectItem->baseEffect, applier));
                }
            }
        };

        for (const auto& effect : condition.effects) {
            scanSpell(effect);
        }

        for (const auto& stackEffect : condition.stackEffects) {
            scanSpell(stackEffect.effect);
        }

        return best;
    }
}

bool ConditionsManager::Apply(RE::Actor* actor, const std::string& conditionName, std::uint32_t stacks,
                              RE::Actor* applier) {
    std::lock_guard lock(conditionsMutex);

    if (!actor || stacks == 0) {
        return false;
    }

    auto it = conditionIndexByName.find(conditionName);

    if (it == conditionIndexByName.end()) {
        logger::warn("Apply: unknown Condition '{}'", conditionName);
        return false;
    }

    if (actor->IsDead()) {
        return false;
    }

    const std::size_t index = it->second;
    const auto& condition = conditions[index];

    const float perStack = ConfigUtils::GetNumericValue(condition.duration);

    if (perStack <= 0.0f) {
        logger::warn("Apply: Condition '{}' has Duration <= 0 -- Duration is the length of one stack, it must be > 0",
                     conditionName);
        return false;
    }

    // ResistValue=: the target's resistance shortens the time this Apply puts on the clock (or stops it landing at
    // all), unless IgnoresResistance lifts it for the applier. Checked before the Opposes= duel so a Condition that
    // doesn't land doesn't beat the ones it opposes.
    float durationFactor = 1.0f;

    if (condition.resistAV != RE::ActorValue::kNone) {
        const float factor = MagicManager::ResistanceFactor(actor, condition.resistAV);

        if (factor != 1.0f && !(applier != actor && ConditionIgnoresResistance(condition, applier))) {
            durationFactor = factor;
        }
    }

    if (durationFactor <= 0.0f) {
        logger::debug("Apply: Condition '{}' fully resisted by {:08X}, did not land", conditionName,
                      actor->GetFormID());
        return false;
    }

    // Opposes=: fight the opposed Conditions first; a loser/tie never lands.
    const std::uint32_t landing = ResolveOpposition(actor, index, stacks);

    if (landing == 0) {
        logger::debug("Apply: Condition '{}' did not land on {:08X} (lost or tied an Opposes= duel)", conditionName,
                      actor->GetFormID());
        return false;
    }

    stacks = landing;

    auto& state = GetOrCreateState(actor->GetFormID(), index);

    // Remembered for the damage credit (see GetEffectApplier): the latest applier wins, none keeps the previous one.
    if (applier) {
        state.applier = applier->CreateRefHandle();
    }

    if (applier) {
        state.durationScale = ConditionEffectScale(condition, applier, MagicManager::EffectScaleKind::Duration);
    }

    // Magnitude: the Condition's abilities are "cast" by the target on itself, so tell the AddTarget hook who the
    // real inflictor is while they are added (base effects below, tier effects in SyncTierEffects).
    const auto applierRef = state.applier.get();
    const MagicManager::ScopedEffectInflictor inflictorScope(applierRef ? applierRef->As<RE::Actor>() : nullptr);

    const bool wasActive = state.active;
    const std::uint32_t oldStacks = wasActive ? state.stacks : 0;

    if (!wasActive) {
        state.active = true;
        state.stacks = 0;
        state.remaining = 0.0f;

        ApplyBaseEffects(actor, condition, true);
        TrackBlind(actor, condition, true);

        if (condition.preventsDetection) {
            DropCombatIfBlind(actor);
        }
    }

    // Each applied stack is Duration more seconds on the clock, up to MaxStacks x Duration. At the
    // cap, applying again just tops the clock back up to full.
    const std::uint32_t maxStacks = MaxStacksOf(condition);
    const float maxRemaining = static_cast<float>(maxStacks) * perStack;

    state.remaining =
        (std::min)(state.remaining + static_cast<float>(stacks) * perStack * durationFactor, maxRemaining);

    const std::uint32_t newStacks = StacksFromRemaining(state.remaining, perStack, maxStacks);

    state.stacks = newStacks;

    SyncTierEffects(actor, condition, state);

    if (newStacks != oldStacks) {
        Dispatch(condition.name, actor, oldStacks, newStacks);
    }

    FireResetEffects(actor, index, state, oldStacks);

    logger::debug("Apply: '{}' on {:08X}: {} -> {} stack(s), {}s on the clock", conditionName, actor->GetFormID(),
                  oldStacks, state.stacks, state.remaining);

    return true;
}

bool ConditionsManager::Remove(RE::Actor* actor, const std::string& conditionName) {
    std::lock_guard lock(conditionsMutex);

    auto it = conditionIndexByName.find(conditionName);

    if (it == conditionIndexByName.end()) {
        return false;
    }

    auto* state = FindState(actor, it->second);

    if (!state || !state->active) {
        return false;
    }

    EndCondition(actor, it->second, *state);

    return true;
}

bool ConditionsManager::RemoveStacks(RE::Actor* actor, const std::string& conditionName, std::uint32_t stacks) {
    std::lock_guard lock(conditionsMutex);

    if (stacks == 0) {
        return false;
    }

    auto it = conditionIndexByName.find(conditionName);

    if (it == conditionIndexByName.end()) {
        return false;
    }

    auto* state = FindState(actor, it->second);

    if (!state || !state->active) {
        return false;
    }

    const float perStack = ConfigUtils::GetNumericValue(conditions[it->second].duration);

    state->remaining -= static_cast<float>(stacks) * perStack;

    // Re-derives the stack count from the shorter clock: ends the Condition if nothing is left,
    // otherwise syncs tier effects and notifies listeners.
    RefreshStacks(actor, it->second, *state);

    return true;
}

std::uint32_t ConditionsManager::GetStacks(RE::Actor* actor, const std::string& conditionName) {
    std::lock_guard lock(conditionsMutex);

    auto it = conditionIndexByName.find(conditionName);

    if (it == conditionIndexByName.end()) {
        return 0;
    }

    auto* state = FindState(actor, it->second);

    return state && state->active ? state->stacks : 0;
}

bool ConditionsManager::HasCondition(RE::Actor* actor, const std::string& conditionName) {
    return GetStacks(actor, conditionName) > 0;
}

namespace {
    bool SpellCarriesBaseEffect(const SpellUtils::ResolvedEffect& effect, const RE::EffectSetting* baseEffect) {
        auto* spell = effect.form ? effect.form->As<RE::SpellItem>() : nullptr;

        if (!spell) {
            return false;
        }

        for (const auto* effectItem : spell->effects) {
            if (effectItem && effectItem->baseEffect == baseEffect) {
                return true;
            }
        }

        return false;
    }
}

float ConditionsManager::GetDamageTakenFactor(RE::Actor* target, RE::ActorValue av, ImmunityManager::DamageType type) {
    if (!target) {
        return 1.0f;
    }

    std::lock_guard lock(conditionsMutex);

    const auto actorIt = actorStates.find(target->GetFormID());

    if (actorIt == actorStates.end()) {
        return 1.0f;
    }

    const auto& perActor = actorIt->second;

    float factor = 1.0f;

    for (std::size_t i = 0; i < conditions.size() && i < perActor.size(); i++) {
        const auto& state = perActor[i];
        const auto& entries = conditions[i].stackDamageTaken;

        if (!state.active || entries.empty()) {
            continue;
        }

        for (const auto& entry : entries) {
            if (entry.av != av || entry.type != type || entry.stacks > state.stacks) {
                continue;
            }

            // Tiers: only the highest tier reached for this DamageType+ActorValue counts.
            const bool superseded =
                std::any_of(entries.begin(), entries.end(), [&](const ResolvedStackDamageTaken& other) {
                    return &other != &entry && other.av == entry.av && other.type == entry.type &&
                           other.stacks <= state.stacks && other.stacks > entry.stacks;
                });

            if (superseded) {
                continue;
            }

            factor *= (std::max)(0.0f, 1.0f + ConfigUtils::GetNumericValue(entry.percent) / 100.0f);
        }
    }

    return factor;
}

RE::Actor* ConditionsManager::GetEffectApplier(RE::Actor* target, const RE::EffectSetting* baseEffect) {
    if (!target || !baseEffect) {
        return nullptr;
    }

    std::lock_guard lock(conditionsMutex);

    const auto actorIt = actorStates.find(target->GetFormID());

    if (actorIt == actorStates.end()) {
        return nullptr;
    }

    const auto& perActor = actorIt->second;

    for (std::size_t i = 0; i < conditions.size() && i < perActor.size(); i++) {
        const auto& state = perActor[i];

        if (!state.active || !state.applier) {
            continue;
        }

        const auto& condition = conditions[i];

        bool carries = std::any_of(
            condition.effects.begin(), condition.effects.end(),
            [&](const SpellUtils::ResolvedEffect& effect) { return SpellCarriesBaseEffect(effect, baseEffect); });

        if (!carries) {
            carries =
                std::any_of(condition.stackEffects.begin(), condition.stackEffects.end(),
                            [&](const ResolvedStackEffect& stackEffect) {
                                return !stackEffect.reset && SpellCarriesBaseEffect(stackEffect.effect, baseEffect);
                            });
        }

        if (!carries) {
            continue;
        }

        // The applier may have unloaded or died since: then the handle no longer resolves and the damage stays
        // credited to the target, as before.
        const auto applierRef = state.applier.get();
        auto* applier = applierRef ? applierRef->As<RE::Actor>() : nullptr;

        return applier && applier != target ? applier : nullptr;
    }

    return nullptr;
}

float ConditionsManager::GetRemaining(RE::Actor* actor, const std::string& conditionName) {
    std::lock_guard lock(conditionsMutex);

    auto it = conditionIndexByName.find(conditionName);

    if (it == conditionIndexByName.end()) {
        return 0.0f;
    }

    auto* state = FindState(actor, it->second);

    return state && state->active ? state->remaining : 0.0f;
}

//=============================================================
// Serialization
//=============================================================

void ConditionsManager::Save(SKSE::SerializationInterface* serialization, std::uint32_t recordType,
                             std::uint32_t /*version*/) {
    std::lock_guard lock(conditionsMutex);

    // Record version 2 adds each Condition's applier, version 3 its duration scale (Trigger ScaleEffectDuration=).
    // Both are read back only for the version that has them, so old saves still load. Written with its own
    // constant: the 'version' the caller passes is not what decides the layout.
    constexpr std::uint32_t kRecordVersion = 3;

    if (!serialization->OpenRecord(recordType, kRecordVersion)) {
        return;
    }

    std::uint32_t actorCount = 0;

    for (const auto& [formID, perActor] : actorStates) {
        for (const auto& state : perActor) {
            if (state.active) {
                actorCount++;
                break;
            }
        }
    }

    SerializationUtils::Write(serialization, actorCount);

    for (const auto& [formID, perActor] : actorStates) {
        std::uint32_t activeCount = 0;

        for (std::size_t i = 0; i < conditions.size() && i < perActor.size(); i++) {
            if (perActor[i].active) {
                activeCount++;
            }
        }

        if (activeCount == 0) {
            continue;
        }

        SerializationUtils::Write(serialization, formID);
        SerializationUtils::Write(serialization, activeCount);

        for (std::size_t i = 0; i < conditions.size() && i < perActor.size(); i++) {
            const auto& state = perActor[i];

            if (!state.active) {
                continue;
            }

            // Only the clock is saved; stacks are re-derived from it on load.
            SerializationUtils::WriteString(serialization, conditions[i].name);
            SerializationUtils::Write(serialization, state.remaining);

            // Who applied it (0 = unknown), so a HoldWhileSource*= check still works after a load.
            const auto applierRef = state.applier.get();
            const RE::FormID applierID = applierRef ? applierRef->GetFormID() : 0;

            SerializationUtils::Write(serialization, applierID);
            // The Duration boost the clock runs under (1 = none).
            SerializationUtils::Write(serialization, state.durationScale);
        }
    }

    logger::info("Saved Conditions for {} actor(s)", actorCount);
}

void ConditionsManager::Load(SKSE::SerializationInterface* serialization, std::uint32_t version) {
    std::lock_guard lock(conditionsMutex);

    struct SavedEntry {
        std::string name;
        float remaining = 0.0f;
        RE::FormID applier = 0;
        float durationScale = 1.0f;
    };

    std::uint32_t actorCount = 0;

    if (!SerializationUtils::Read(serialization, actorCount)) {
        logger::error("Conditions: could not read the saved actor count, skipping");
        return;
    }

    std::uint32_t restoredActors = 0;

    for (std::uint32_t a = 0; a < actorCount; a++) {
        RE::FormID savedFormID = 0;
        std::uint32_t entryCount = 0;

        if (!SerializationUtils::Read(serialization, savedFormID) ||
            !SerializationUtils::Read(serialization, entryCount)) {
            logger::error("Conditions: save data ended unexpectedly, dropping the rest");
            break;
        }

        // Consume this actor's whole block first, no matter what, so the stream stays aligned even if
        // the FormID fails to resolve.
        std::vector<SavedEntry> entries;

        for (std::uint32_t i = 0; i < entryCount; i++) {
            SavedEntry entry;

            SerializationUtils::ReadString(serialization, entry.name);
            SerializationUtils::Read(serialization, entry.remaining);

            if (version >= 2) {
                SerializationUtils::Read(serialization, entry.applier);
            }

            if (version >= 3) {
                SerializationUtils::Read(serialization, entry.durationScale);
            }

            entries.push_back(std::move(entry));
        }

        RE::FormID resolvedFormID = 0;

        if (!serialization->ResolveFormID(savedFormID, resolvedFormID)) {
            logger::warn("Could not resolve saved actor FormID {:08X}, dropping its Conditions", savedFormID);
            continue;
        }

        auto* actor = RE::TESForm::LookupByID<RE::Actor>(resolvedFormID);

        if (!actor) {
            logger::warn("Saved actor {:08X} no longer exists, dropping its Conditions", resolvedFormID);
            continue;
        }

        for (const auto& entry : entries) {
            auto nameIt = conditionIndexByName.find(entry.name);

            if (nameIt == conditionIndexByName.end()) {
                logger::warn("Loaded save data for unknown Condition '{}', ignoring", entry.name);
                continue;
            }

            const auto& condition = conditions[nameIt->second];

            const std::uint32_t stacks = StacksFromRemaining(
                entry.remaining, ConfigUtils::GetNumericValue(condition.duration), MaxStacksOf(condition));

            if (stacks == 0) {
                continue;
            }

            auto& state = GetOrCreateState(actor->GetFormID(), nameIt->second);

            state.active = true;
            state.remaining = entry.remaining;
            state.stacks = stacks;

            // A corrupt/old value must never stall or reverse the clock.
            state.durationScale =
                (std::isfinite(entry.durationScale) && entry.durationScale > 0.01f) ? entry.durationScale : 1.0f;

            // The applier, if it still resolves to a loaded actor (the load order may have changed).
            if (entry.applier != 0) {
                RE::FormID resolvedApplier = 0;

                if (serialization->ResolveFormID(entry.applier, resolvedApplier)) {
                    auto* applierActor = RE::TESForm::LookupByID<RE::Actor>(resolvedApplier);

                    if (applierActor && applierActor != actor) {
                        state.applier = applierActor->CreateRefHandle();
                    }
                }
            }

            // Re-add the effects (AddSpell is idempotent): the runtime state was cleared before this load,
            // so tier effects start "not active" and get synced from stacks. Listeners aren't notified,
            // as with any other load-restore.
            ApplyBaseEffects(actor, condition, true);
            TrackBlind(actor, condition, true);
            SyncTierEffects(actor, condition, state);
        }

        restoredActors++;
    }

    logger::info("Loaded Conditions for {} actor(s)", restoredActors);
}

// Runtime-only. Effects already on actors live in the game's own save data, so they aren't ended here.
void ConditionsManager::ClearRuntimeState() {
    std::lock_guard lock(conditionsMutex);

    actorStates.clear();
    lastInterruptTime.clear();

    std::lock_guard blindLock(blindMutex);

    blindActors.clear();
    blindActorCount = 0;
}

bool ConditionsManager::IsBlind(RE::Actor* actor) {
    if (!actor || blindActorCount.load(std::memory_order_relaxed) == 0) {
        return false;
    }

    std::lock_guard lock(blindMutex);

    return blindActors.count(actor->GetFormID()) > 0;
}