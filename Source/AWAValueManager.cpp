#include "AWAValueManager.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <sstream>
#include <unordered_map>
#include <vector>

#include "AWAAlchemyManager.h"
#include "AWACombatManager.h"
#include "AWAConfigLog.h"
#include "AWAConfigManager.h"
#include "AWAConfigUtils.h"
#include "AWAExpressionUtils.h"
#include "AWAFormUtils.h"
#include "AWAMagicManager.h"
#include "AWASchedulerManager.h"
#include "AWASerializationUtils.h"
#include "AWASpellUtils.h"
#include "RE/P/PlayerCharacter.h"
#include "RE/U/UI.h"
#include "SKSE/SKSE.h"

namespace logger = SKSE::log;

namespace {

    //=========================================================
    // Resolved (runtime) data, built once in LoadValues() from
    // ConfigManager::GetValues()
    //=========================================================

    //
    // Condition= gate on a Rule= (a comma-separated list, ALL must hold;
    // each entry can be negated with "!"). NotInCombat/InCombat take no
    // argument; HasMagicEffect/HasMagicEffectKeyword/HasKeyword/IsRace
    // each resolve their "(Arg)" into ResolvedCondition::form at
    // LoadValues() time -- see EvaluateCondition for how each is
    // actually checked.
    //
    // HasMagicEffect checks ONE specific Magic Effect (by EditorID);
    // HasMagicEffectKeyword checks whether ANY currently active magic
    // effect on the actor has that Keyword (same idea as Papyrus'
    // HasMagicEffectWithKeyword).
    //
    enum class ConditionType {
        None,
        Unknown,
        NotInCombat,
        InCombat,
        HasMagicEffect,
        HasMagicEffectKeyword,
        HasKeyword,
        IsRace
    };

    struct ResolvedCondition {
        ConditionType type = ConditionType::Unknown;
        RE::TESForm* form = nullptr;  // null for NotInCombat/InCombat, or if resolution failed
        bool negate = false;
    };

    //
    // Same three helpers TriggerManager keeps for its Source/Target
    // Has*= conditions -- duplicated here rather than shared, since
    // there's no common actor-conditions header between the two yet.
    //
    bool ActorHasKeyword(RE::Actor* actor, RE::BGSKeyword* keyword) {
        if (!actor || !keyword) {
            return false;
        }

        if (auto* base = actor->GetActorBase()) {
            auto* baseKeywordForm = base->As<RE::BGSKeywordForm>();

            if (baseKeywordForm && baseKeywordForm->HasKeyword(keyword)) {
                return true;
            }
        }

        if (auto* race = actor->GetRace()) {
            auto* raceKeywordForm = race->As<RE::BGSKeywordForm>();

            if (raceKeywordForm && raceKeywordForm->HasKeyword(keyword)) {
                return true;
            }
        }

        return false;
    }

    bool ActorIsRace(RE::Actor* actor, RE::TESRace* race) {
        if (!actor || !race) {
            return false;
        }

        return actor->GetRace() == race;
    }

    bool ActorHasMagicEffect(RE::Actor* actor, RE::EffectSetting* effect) {
        if (!actor || !effect) {
            return false;
        }

        auto* magicTarget = actor->AsMagicTarget();

        return magicTarget && magicTarget->HasMagicEffect(effect);
    }

    //
    // true if ANY active (non-inactive) magic effect on the actor has
    // 'keyword' on its base Magic Effect.
    //
    bool ActorHasMagicEffectKeyword(RE::Actor* actor, RE::BGSKeyword* keyword) {
        if (!actor || !keyword) {
            return false;
        }

        auto* magicTarget = actor->AsMagicTarget();
        auto* effects = magicTarget ? magicTarget->GetActiveEffectList() : nullptr;

        if (!effects) {
            return false;
        }

        for (auto* activeEffect : *effects) {
            if (!activeEffect || activeEffect->flags.any(RE::ActiveEffect::Flag::kInactive)) {
                continue;
            }

            auto* base = activeEffect->effect ? activeEffect->effect->baseEffect : nullptr;

            if (base && base->HasKeyword(keyword)) {
                return true;
            }
        }

        return false;
    }

    struct ResolvedThreshold {
        float minValue = 0.0f;
        float maxValue = 0.0f;

        std::vector<std::string> effectLabels;
    };

    //
    // The optional "Damage(Health):Excess"-style entry inside
    // Overflow=. Unlike the Keyword/Perk/Spell overflow effects (which
    // toggle on/off like a Threshold range), this fires once per
    // ModifyValue() call, for exactly the portion of THAT change which
    // pushed further into overflow -- see ModifyValue for why (firing
    // it on every recalculation instead would double-count the same
    // static excess over and over).
    //
    struct ResolvedOverflowDamage {
        bool hasDamage = false;
        RE::ActorValue targetAV = RE::ActorValue::kHealth;
        Expression::CompiledExpression expression;
    };

    enum class PotionFilterKind { Potion, Keyword, Plugin };

    struct PotionFilterEntry {
        PotionFilterKind kind = PotionFilterKind::Potion;
        bool negate = false;
        RE::TESForm* form = nullptr;  // Potion/Keyword; nullptr = nunca casa
        std::string plugin;           // Plugin
    };

    bool EntryMatches(const PotionFilterEntry& e, RE::AlchemyItem* potion) {
        switch (e.kind) {
            case PotionFilterKind::Potion:
                return e.form && e.form == potion;
            case PotionFilterKind::Keyword: {
                auto* kw = e.form ? e.form->As<RE::BGSKeyword>() : nullptr;
                return kw && potion->HasKeyword(kw);
            }
            case PotionFilterKind::Plugin: {
                auto* file = potion->GetFile(0);
                return file && _stricmp(file->GetFilename().data(), e.plugin.c_str()) == 0;
            }
        }
        return false;
    }

    bool PotionMatchesFilter(const std::vector<PotionFilterEntry>& filter, RE::AlchemyItem* potion) {
        bool hasPositive = false, positiveMatched = false;

        for (const auto& e : filter) {
            bool m = EntryMatches(e, potion);

            if (e.negate) {
                if (m) return false;
            } else {
                hasPositive = true;
                positiveMatched |= m;
            }
        }

        return !hasPositive || positiveMatched;
    }

    struct ResolvedRule {
        ValueEventType event = ValueEventType::Every;

        //
        // Only meaningful when event == ValueEventType::TriggerEvent --
        // which specific TriggerType (HitWeaponMelee, SpellCastSelf,
        // MagicEffectApply, ...) this rule reacts to.
        //
        TriggerType triggerType = TriggerType::HitWeaponMelee;

        //
        // Raw text from the .ini: "Source"/"Target" for TriggerEvent
        // (which side of the event owns this Value -- see
        // ProcessValueRulesForEvent for the exact mapping), the
        // interval in seconds for Every (see everySeconds below,
        // already parsed), unused for DrinkPotion.
        //
        std::string eventArg;
        std::uint32_t everySeconds = 1;

        Expression::CompiledExpression expression;

        //
        // Raw name, kept for logging -- ConditionType/conditionForm
        // below are what EvaluateCondition actually uses at runtime.
        //
        std::string condition;

        //
        // Every entry of Condition= -- ALL must pass (see
        // EvaluateCondition). Empty = no condition.
        //
        std::vector<ResolvedCondition> conditions;

        //
        // (Each ResolvedCondition::form is resolved once at LoadValues():
        // a condition whose form failed to resolve makes the whole rule
        // never apply -- same "warn and skip" spirit as an unresolved
        // TriggerEvent filter -- even when negated with "!".)
        //

        std::vector<PotionFilterEntry> potionFilter;
    };

    struct ResolvedValue {
        std::string name;

        float minValue = 0.0f;
        float maxValue = 0.0f;
        float defaultValue = 0.0f;

        std::vector<ResolvedRule> rules;
        std::vector<ResolvedThreshold> thresholds;

        std::vector<std::string> overflowEffectLabels;
        ResolvedOverflowDamage overflowDamage;

        //
        // Every effect referenced by any Threshold/Overflow entry,
        // keyed by its label -- looked up when applying/removing by
        // name during the enter/exit diff.
        //
        std::unordered_map<std::string, SpellUtils::ResolvedEffect> effectsByLabel;

        bool hud = false;
        std::string hudName;
        std::string hudValueColor;
        std::string hudBackgroundColor;
        std::string hudIconColor;
        std::string iconPath;

        RE::TESGlobal* resolvedReflectOnGlobal = nullptr;

        //
        // AttackDamageMultiplier= -- compiled once in LoadValues().
        //
        bool hasAttackDamageMultiplier = false;
        Expression::CompiledExpression attackDamageMultiplier;

        //
        // ClampToMax= -- the raw accumulator stops at maxValue (no
        // overflow) instead of only the effective value being clamped.
        //
        bool clampToMax = false;
    };

    // Guards every container below (values, valueIndexByName, actorStates): the combat/magic listeners, the 1 s tick,
    // Papyrus/Trigger/UI calls and ReloadConfig() (LoadValues) can run on different threads. Recursive because the
    // listeners call the public getters/setters, and a change listener may call back in. hudValues has its own leaf
    // lock (hudMutex) so the UI can read it while holding its own lock without risking an inversion.
    std::recursive_mutex valuesMutex;
    std::mutex hudMutex;

    // Game clock (hours) seen by the previous processed tick, -1 = none yet (after a load/revert): used to detect a
    // jump of the game time (Wait, Sleep, fast travel), which pauses the 1-second tick and would skip the decay.
    float lastHoursPassed = -1.0f;

    // A normal tick is ~1 game-clock second; more than this many means the clock jumped.
    constexpr float kClockJumpSeconds = 10.0f;

    std::vector<ResolvedValue> values;
    std::unordered_map<std::string, std::size_t> valueIndexByName;

    //
    // Snapshot of every HUD=true Value's static config, rebuilt
    // alongside `values` in LoadValues() -- see
    // ValueManager::ValueHUDInfo.
    //
    std::vector<ValueManager::ValueHUDInfo> hudValues;

    std::vector<ValueManager::ValueHUDListener> hudListeners;

    std::vector<ValueManager::ValueChangeListener> changeListeners;

    void Dispatch(const ValueManager::ValueChangeEvent& event) {
        for (auto& listener : changeListeners) {
            listener(event);
        }
    }

    std::vector<ValueManager::ValueThresholdListener> thresholdListeners;

    void DispatchThreshold(const ValueManager::ValueThresholdEvent& event) {
        for (auto& listener : thresholdListeners) {
            listener(event);
        }
    }

    std::vector<ValueManager::ValueOverflowListener> overflowListeners;

    void DispatchOverflow(const ValueManager::ValueOverflowEvent& event) {
        for (auto& listener : overflowListeners) {
            listener(event);
        }
    }

    //=========================================================
    // Per-actor runtime state
    //=========================================================

    struct ActorValueState {
        bool initialized = false;

        //
        // The real accumulator -- never clamped to maxValue (only to
        // minValue, a hard floor). GetValue()/HUD/Threshold all use
        // clamp(rawValue, min, max) instead; anything above max is
        // "overflow" (see ModifyValue/RecalculateThresholdsAndOverflow).
        //
        float rawValue = 0.0f;

        //
        // Labels of every Threshold/Overflow effect currently applied
        // to this actor for this Value -- compared against the newly
        // computed set on every change so effects that persist across
        // a transition aren't removed and reapplied for nothing.
        //
        std::vector<std::string> activeEffectLabels;

        //
        // Index into ResolvedValue::thresholds of the range currently
        // active for this actor, or -1 if none -- lets
        // RecalculateThresholdsAndOverflow tell a genuine range change
        // (dispatch ValueThresholdExit/Enter) from effect labels merely
        // being re-diffed for an unrelated reason.
        //
        int activeThresholdIndex = -1;

        //
        // One counter per rule in ResolvedValue::rules (unused unless
        // that rule is Every) -- incremented once per TickValues()
        // call, firing the rule once it reaches everySeconds.
        //
        std::vector<std::uint32_t> everyCounters;
    };

    //
    // FormID -> one ActorValueState per Value (indices line up with
    // the `values` vector above). Works for any actor, not just the
    // player. Entries are cleared when that specific actor unloads
    // (see ObjectLoadedSink below) -- so whatever's still in here at
    // save time is, by construction, still relevant, and Save()
    // persists all of it rather than filtering to the player only.
    //
    std::unordered_map<RE::FormID, std::vector<ActorValueState>> actorStates;

    ActorValueState& GetOrCreateState(RE::Actor* actor, std::size_t valueIndex) {
        auto& perActor = actorStates[actor->GetFormID()];

        if (perActor.size() < values.size()) {
            perActor.resize(values.size());
        }

        auto& state = perActor[valueIndex];

        if (!state.initialized) {
            state.rawValue = values[valueIndex].defaultValue;
            state.everyCounters.assign(values[valueIndex].rules.size(), 0);
            state.initialized = true;
        }

        return state;
    }

    //=========================================================
    // Effect resolution (Threshold=/Overflow= entries)
    //=========================================================

    //
    // Parses the optional "Damage(ActorValueName):Expression" entry
    // inside Overflow=. Returns false if token isn't a Damage(...)
    // entry at all (not an error -- caller falls back to treating it
    // as a normal Keyword/Perk/Spell/Ability effect reference).
    //
    bool TryParseOverflowDamage(const std::string& token, ResolvedOverflowDamage& out) {
        if (token.rfind("Damage(", 0) != 0) {
            return false;
        }

        auto closeParen = token.find(')');

        if (closeParen == std::string::npos) {
            ConfigLog::Get()->error("Malformed Overflow damage entry '{}': missing ')'", token);
            out.hasDamage = false;
            return true;
        }

        std::string avName = token.substr(7, closeParen - 7);

        auto colon = token.find(':', closeParen);

        if (colon == std::string::npos) {
            ConfigLog::Get()->error("Malformed Overflow damage entry '{}': missing ':' before the expression", token);
            out.hasDamage = false;
            return true;
        }

        std::string exprText = token.substr(colon + 1);

        RE::ActorValue av;

        if (avName == "Health") {
            av = RE::ActorValue::kHealth;
        } else if (avName == "Magicka") {
            av = RE::ActorValue::kMagicka;
        } else if (avName == "Stamina") {
            av = RE::ActorValue::kStamina;
        } else {
            ConfigLog::Get()->error(
                "Overflow damage entry '{}': unknown ActorValue '{}' (supported: Health, Magicka, Stamina)", token,
                avName);
            out.hasDamage = false;
            return true;
        }

        Expression::CompiledExpression expr;

        if (!Expression::Compile(exprText, expr)) {
            out.hasDamage = false;
            return true;
        }

        out.hasDamage = true;
        out.targetAV = av;
        out.expression = std::move(expr);
        return true;
    }

    //
    // Recomputes which Threshold/Overflow effects should be active
    // for state.rawValue right now, and diffs against what was active
    // before: names leaving the set are removed, names entering are
    // applied, names present in both are left alone entirely (no
    // remove+reapply "flicker").
    //
    void RecalculateThresholdsAndOverflow(RE::Actor* actor, const ResolvedValue& value, ActorValueState& state) {
        std::vector<std::string> newActive;

        float displayValue = std::clamp(state.rawValue, value.minValue, value.maxValue);

        int newThresholdIndex = -1;

        for (std::size_t i = 0; i < value.thresholds.size(); i++) {
            const auto& threshold = value.thresholds[i];

            if (displayValue >= threshold.minValue && displayValue <= threshold.maxValue) {
                newActive.insert(newActive.end(), threshold.effectLabels.begin(), threshold.effectLabels.end());
                newThresholdIndex = static_cast<int>(i);
                break;
            }
        }

        if (newThresholdIndex != state.activeThresholdIndex) {
            if (state.activeThresholdIndex >= 0) {
                const auto& oldThreshold = value.thresholds[state.activeThresholdIndex];

                ValueManager::ValueThresholdEvent event;
                event.valueName = value.name;
                event.actor = actor;
                event.minValue = oldThreshold.minValue;
                event.maxValue = oldThreshold.maxValue;
                event.entered = false;

                DispatchThreshold(event);
            }

            if (newThresholdIndex >= 0) {
                const auto& newThreshold = value.thresholds[newThresholdIndex];

                ValueManager::ValueThresholdEvent event;
                event.valueName = value.name;
                event.actor = actor;
                event.minValue = newThreshold.minValue;
                event.maxValue = newThreshold.maxValue;
                event.entered = true;

                DispatchThreshold(event);
            }

            state.activeThresholdIndex = newThresholdIndex;
        }

        if (state.rawValue > value.maxValue) {
            newActive.insert(newActive.end(), value.overflowEffectLabels.begin(), value.overflowEffectLabels.end());
        }

        for (const auto& oldLabel : state.activeEffectLabels) {
            if (std::find(newActive.begin(), newActive.end(), oldLabel) != newActive.end()) {
                continue;
            }

            auto it = value.effectsByLabel.find(oldLabel);

            if (it != value.effectsByLabel.end()) {
                SpellUtils::ApplyOrRemoveEffect(actor, it->second, false);
            }
        }

        for (const auto& newLabel : newActive) {
            if (std::find(state.activeEffectLabels.begin(), state.activeEffectLabels.end(), newLabel) !=
                state.activeEffectLabels.end()) {
                continue;
            }

            auto it = value.effectsByLabel.find(newLabel);

            if (it != value.effectsByLabel.end()) {
                SpellUtils::ApplyOrRemoveEffect(actor, it->second, true);
            }
        }

        state.activeEffectLabels = std::move(newActive);
    }

    //=========================================================
    // Conditions (Condition=Name on a Rule=)
    //
    // Deliberately a tiny hardcoded set for now -- grows as new needs
    // come up, same as the global expression variables below.
    //=========================================================

    bool EvaluateSingleCondition(const ResolvedCondition& condition, RE::Actor* actor) {
        switch (condition.type) {
            case ConditionType::None:
                return true;

            case ConditionType::Unknown:
                return false;

            case ConditionType::NotInCombat:
                return actor && !actor->IsInCombat();

            case ConditionType::InCombat:
                return actor && actor->IsInCombat();

            case ConditionType::HasMagicEffect:
                return actor && condition.form && ActorHasMagicEffect(actor, condition.form->As<RE::EffectSetting>());

            case ConditionType::HasMagicEffectKeyword:
                return actor && condition.form &&
                       ActorHasMagicEffectKeyword(actor, condition.form->As<RE::BGSKeyword>());

            case ConditionType::HasKeyword:
                return actor && condition.form && ActorHasKeyword(actor, condition.form->As<RE::BGSKeyword>());

            case ConditionType::IsRace:
                return actor && condition.form && ActorIsRace(actor, condition.form->As<RE::TESRace>());
        }

        return false;
    }

    //
    // ALL of the rule's conditions must hold. An unknown condition, or
    // one whose form couldn't be resolved, makes the rule never apply
    // -- "!" does NOT turn that into "always applies".
    //
    bool EvaluateCondition(const ResolvedRule& rule, RE::Actor* actor) {
        for (const auto& condition : rule.conditions) {
            bool needsForm = condition.type == ConditionType::HasMagicEffect ||
                             condition.type == ConditionType::HasMagicEffectKeyword ||
                             condition.type == ConditionType::HasKeyword || condition.type == ConditionType::IsRace;

            if (condition.type == ConditionType::Unknown || (needsForm && !condition.form)) {
                return false;
            }

            bool result = EvaluateSingleCondition(condition, actor);

            if (condition.negate) {
                result = !result;
            }

            if (!result) {
                return false;
            }
        }

        return true;
    }

    //=========================================================
    // Expression variable contexts, one per event source
    //=========================================================

    //
    // Variables always available, regardless of event source.
    // Deliberately minimal (just what Adrenaline/Toxicity need) --
    // extend here when a future Value needs more (Health, GameHour,
    // Difficulty, etc. were floated in the design discussion but
    // aren't wired up yet).
    //
    bool GetBaseVariable(const std::string& name, RE::Actor* actor, const ResolvedValue& value, float currentRaw,
                         float& outValue) {
        if (name == "CurrentValue") {
            outValue = currentRaw;
            return true;
        }

        if (name == "MaxValue") {
            outValue = value.maxValue;
            return true;
        }

        if (name == "MinValue") {
            outValue = value.minValue;
            return true;
        }

        if (name == "Level") {
            outValue = actor ? static_cast<float>(actor->GetLevel()) : 0.0f;
            return true;
        }

        return false;
    }

    class OnHitVariableContext : public Expression::IVariableContext {
    public:
        OnHitVariableContext(RE::Actor* owner, const ResolvedValue& value, float currentRaw,
                             const CombatManager::CombatHitEvent& event)
            : owner_(owner), value_(value), currentRaw_(currentRaw), event_(event) {}

        bool GetVariable(const std::string& name, float& outValue) const override {
            if (name == "PowerAttack") {
                outValue = event_.powerAttack ? 1.0f : 0.0f;
                return true;
            }

            if (name == "SneakAttack") {
                outValue = event_.sneakAttack ? 1.0f : 0.0f;
                return true;
            }

            if (name == "Blocked") {
                outValue = event_.blocked ? 1.0f : 0.0f;
                return true;
            }

            return GetBaseVariable(name, owner_, value_, currentRaw_, outValue);
        }

    private:
        RE::Actor* owner_;
        const ResolvedValue& value_;
        float currentRaw_;
        const CombatManager::CombatHitEvent& event_;
    };

    class EveryVariableContext : public Expression::IVariableContext {
    public:
        EveryVariableContext(RE::Actor* actor, const ResolvedValue& value, float currentRaw)
            : actor_(actor), value_(value), currentRaw_(currentRaw) {}

        bool GetVariable(const std::string& name, float& outValue) const override {
            return GetBaseVariable(name, actor_, value_, currentRaw_, outValue);
        }

    private:
        RE::Actor* actor_;
        const ResolvedValue& value_;
        float currentRaw_;
    };

    class DrinkPotionVariableContext : public Expression::IVariableContext {
    public:
        DrinkPotionVariableContext(RE::Actor* actor, const ResolvedValue& value, float currentRaw, float magnitude,
                                   float duration, float potionValue, const RE::AlchemyItem* potion)
            : actor_(actor),
              value_(value),
              currentRaw_(currentRaw),
              magnitude_(magnitude),
              duration_(duration),
              potionValue_(potionValue),
              potion_(potion) {}

        bool GetVariable(const std::string& name, float& outValue) const override {
            if (name == "PotionMagnitude") {
                outValue = magnitude_;
                return true;
            }

            if (name == "PotionDuration") {
                outValue = duration_;
                return true;
            }

            if (name == "PotionValue") {
                outValue = potionValue_;
                return true;
            }

            // PotionMagnitude<N> / PotionDuration<N>: the N-th effect of the potion (0-based, in the potion's own
            // order);
            // 0 when the potion has no such effect. The plain PotionMagnitude / PotionDuration above are the AVERAGES.
            if (GetEffectVariable(name, outValue)) {
                return true;
            }

            return GetBaseVariable(name, actor_, value_, currentRaw_, outValue);
        }

    private:
        bool GetEffectVariable(const std::string& name, float& outValue) const {
            constexpr std::string_view magnitudePrefix = "PotionMagnitude";
            constexpr std::string_view durationPrefix = "PotionDuration";

            const bool isMagnitude = name.rfind(magnitudePrefix, 0) == 0;
            const bool isDuration = !isMagnitude && name.rfind(durationPrefix, 0) == 0;

            if (!isMagnitude && !isDuration) {
                return false;
            }

            const std::string digits = name.substr(isMagnitude ? magnitudePrefix.size() : durationPrefix.size());

            if (digits.empty() ||
                !std::all_of(digits.begin(), digits.end(), [](unsigned char c) { return std::isdigit(c); })) {
                return false;
            }

            const std::size_t index = std::stoul(digits);

            outValue = 0.0f;

            if (potion_ && index < potion_->effects.size()) {
                if (const auto* effect = potion_->effects[static_cast<std::uint32_t>(index)]) {
                    outValue =
                        isMagnitude ? effect->effectItem.magnitude : static_cast<float>(effect->effectItem.duration);
                }
            }

            return true;
        }

        const RE::AlchemyItem* potion_;

    private:
        RE::Actor* actor_;
        const ResolvedValue& value_;
        float currentRaw_;
        float magnitude_;
        float duration_;
        float potionValue_;
    };

    class AttackDamageContext : public Expression::IVariableContext {
    public:
        AttackDamageContext(RE::Actor* owner, const ResolvedValue& value, float currentEffective, float damage)
            : owner_(owner), value_(value), currentEffective_(currentEffective), damage_(damage) {}

        bool GetVariable(const std::string& name, float& outValue) const override {
            if (name == "Damage") {
                outValue = damage_;
                return true;
            }

            return GetBaseVariable(name, owner_, value_, currentEffective_, outValue);
        }

    private:
        RE::Actor* owner_;
        const ResolvedValue& value_;
        float currentEffective_;
        float damage_;
    };

    class OverflowDamageContext : public Expression::IVariableContext {
    public:
        explicit OverflowDamageContext(float excess) : excess_(excess) {}

        bool GetVariable(const std::string& name, float& outValue) const override {
            if (name == "Excess") {
                outValue = excess_;
                return true;
            }

            return false;
        }

    private:
        float excess_;
    };

    //=========================================================
    // Applying a change
    //=========================================================

    void ModifyValue(RE::Actor* actor, std::size_t valueIndex, float delta) {
        if (!actor || delta == 0.0f) {
            return;
        }

        auto& value = values[valueIndex];
        auto& state = GetOrCreateState(actor, valueIndex);

        float oldRaw = state.rawValue;
        float newRaw = std::max(value.minValue, oldRaw + delta);

        if (value.clampToMax) {
            newRaw = std::min(newRaw, value.maxValue);
        }

        //
        // delta != 0 doesn't mean anything actually moved -- a
        // negative delta while already sitting at minValue clamps
        // right back to the same number. Bail out before touching
        // state/thresholds/logging, or a repeating rule (ex:
        // Every(1):-1) spams this every tick forever once an actor
        // hits the floor.
        //
        if (newRaw == oldRaw) {
            return;
        }

        state.rawValue = newRaw;

        //
        // Delta-based, not total-based: only the portion of THIS
        // change that pushes further past maxValue counts, not the
        // total excess already sitting there -- otherwise a static
        // excess would re-trigger damage/ValueOverflow on every single
        // recalculation instead of once when it's actually created.
        // Computed unconditionally (not just when Overflow=Damage(...)
        // is configured) since ValueOverflow itself doesn't require it.
        //
        float oldExcess = std::max(0.0f, oldRaw - value.maxValue);
        float newExcess = std::max(0.0f, newRaw - value.maxValue);
        float excessIncrease = newExcess - oldExcess;

        if (value.overflowDamage.hasDamage && excessIncrease > 0.0f) {
            OverflowDamageContext context(excessIncrease);
            float damage = Expression::Evaluate(value.overflowDamage.expression, context);

            if (damage > 0.0f) {
                if (auto* avOwner = actor->AsActorValueOwner()) {
                    avOwner->ModActorValue(RE::ACTOR_VALUE_MODIFIER::kDamage, value.overflowDamage.targetAV, -damage);
                }
            }
        }

        RecalculateThresholdsAndOverflow(actor, value, state);

        logger::debug("Value '{}' for actor {:08X}: {:.1f} -> {:.1f}", value.name, actor->GetFormID(), oldRaw, newRaw);

        if (excessIncrease > 0.0f) {
            ValueManager::ValueOverflowEvent event;
            event.valueName = value.name;
            event.actor = actor;
            event.excess = excessIncrease;

            DispatchOverflow(event);
        }

        //
        // ValueIncrease/ValueDecrease fire on the effective (clamped)
        // value, same number GetValue() returns -- not the raw
        // accumulator, so a change that only affects the overflow
        // portion (already above maxValue) doesn't spuriously dispatch.
        //
        float oldEffective = std::clamp(oldRaw, value.minValue, value.maxValue);
        float newEffective = std::clamp(newRaw, value.minValue, value.maxValue);

        if (oldEffective != newEffective) {
            ValueManager::ValueChangeEvent event;
            event.valueName = value.name;
            event.actor = actor;
            event.oldValue = oldEffective;
            event.newValue = newEffective;

            Dispatch(event);

            if (value.resolvedReflectOnGlobal && actor == RE::PlayerCharacter::GetSingleton()) {
                value.resolvedReflectOnGlobal->value = newEffective;
            }
        }
    }

    //=========================================================
    // Event dispatch
    //=========================================================

    //
    // Shared by every TriggerEvent-based Rule=, regardless of which
    // event source it came from (hit, spell cast, magic effect apply)
    // -- same idea as TriggerManager::ProcessTriggersForEvent.
    // sourceActor/targetActor map onto the rule's generic "Target"
    // (caused the event) / "Source" (received it) roles -- note this is
    // the opposite of TriggerManager's Source/Target convention;
    // "Source" here is just the renamed "Self" (see eventArg below),
    // Target's meaning was left untouched. Either can be
    // null if that source doesn't have a clear one (ex:
    // SpellCastNotSelf has no resolved target yet). hitEvent is only
    // non-null for Hit* event types -- it's what lets OnHitVariableContext
    // expose PowerAttack/SneakAttack/Blocked; SpellCast*/MagicEffectApply
    // rules fall back to the base variable set (no hit-only extras).
    //
    void ProcessValueRulesForEvent(TriggerType eventType, RE::Actor* sourceActor, RE::Actor* targetActor,
                                   const CombatManager::CombatHitEvent* hitEvent) {
        for (std::size_t valueIndex = 0; valueIndex < values.size(); valueIndex++) {
            const auto& value = values[valueIndex];

            for (const auto& rule : value.rules) {
                if (rule.event != ValueEventType::TriggerEvent || rule.triggerType != eventType) {
                    continue;
                }

                //
                // "Source" arg (renamed from the old "Self") -> this
                // Value's owner is whoever RECEIVED the event (victim/
                // target). "Target" arg -- and anything else, including
                // an empty/unset eventArg -- keeps its original meaning:
                // the owner is whoever CAUSED it (attacker on a hit,
                // caster on a spell cast/magic effect apply).
                //
                RE::Actor* owner = rule.eventArg == "Source" ? targetActor : sourceActor;

                if (!owner) {
                    continue;
                }

                if (!EvaluateCondition(rule, owner)) {
                    continue;
                }

                auto& state = GetOrCreateState(owner, valueIndex);

                float delta;

                if (hitEvent) {
                    OnHitVariableContext context(owner, value, state.rawValue, *hitEvent);
                    delta = Expression::Evaluate(rule.expression, context);
                } else {
                    EveryVariableContext context(owner, value, state.rawValue);
                    delta = Expression::Evaluate(rule.expression, context);
                }

                ModifyValue(owner, valueIndex, delta);
            }
        }
    }

    void OnCombatHitForValues(const CombatManager::CombatHitEvent& event) {
        std::lock_guard lock(valuesMutex);

        if (event.victimDead) {
            return;
        }
        TriggerType hitType;

        if (event.weaponHit && event.meleeWeapon) {
            hitType = TriggerType::HitWeaponMelee;
        } else if (event.weaponHit && event.rangedWeapon) {
            hitType = TriggerType::HitWeaponRanged;
        } else if (event.spell && event.concentrationSpell) {
            hitType = TriggerType::HitMagicConcentration;
        } else if (event.spell && !event.concentrationSpell) {
            hitType = TriggerType::HitMagicNonConcentration;
        } else {
            return;
        }

        ProcessValueRulesForEvent(hitType, event.attacker, event.victim, &event);

        //
        // Additive, not exclusive -- same as Trigger/Skill: a rule
        // listening for plain HitWeaponMelee still fires on power
        // attacks too (dispatched above); this is only for rules that
        // specifically want power attacks and nothing else.
        //
        if (hitType == TriggerType::HitWeaponMelee && event.powerAttack) {
            ProcessValueRulesForEvent(TriggerType::HitWeaponMeleePowerAttack, event.attacker, event.victim, &event);
        }
    }

    void OnSpellCastForValues(const MagicManager::SpellCastEvent& event) {
        std::lock_guard lock(valuesMutex);

        if (!event.caster) {
            return;
        }

        TriggerType castType = event.self ? TriggerType::SpellCastSelf : TriggerType::SpellCastNotSelf;

        //
        // Same caveat as TriggerManager::OnSpellCastForTriggers: for a
        // non-self cast, the actual target isn't known yet at cast
        // time -- only MagicEffectApply/the Hit event know that -- so
        // a SpellCastNotSelf rule with eventArg=Source simply won't
        // have an owner to apply to.
        //
        RE::Actor* targetActor = event.self ? event.caster : nullptr;

        ProcessValueRulesForEvent(castType, event.caster, targetActor, nullptr);
    }

    void OnMagicEffectApplyForValues(const MagicManager::MagicEffectApplyEvent& event) {
        std::lock_guard lock(valuesMutex);

        if (!event.target) {
            return;
        }

        ProcessValueRulesForEvent(TriggerType::MagicEffectApply, event.caster, event.target, nullptr);
    }

    //
    // Maps CombatManager::CombatStateEvent's transition onto the
    // shared TriggerType vocabulary -- Source=actor (whose state
    // changed), Target=target (their associated combat target, may be
    // null). Unchanged transitions (including the "no previous state
    // yet" case) don't correspond to any of the four TriggerTypes, so
    // they're simply not dispatched.
    //
    void OnCombatStateForValues(const CombatManager::CombatStateEvent& event) {
        std::lock_guard lock(valuesMutex);

        TriggerType eventType;

        switch (event.transition) {
            case CombatManager::CombatStateTransition::EnteredCombat:
                eventType = TriggerType::EnteredCombat;
                break;
            case CombatManager::CombatStateTransition::ExitedCombat:
                eventType = TriggerType::ExitedCombat;
                break;
            case CombatManager::CombatStateTransition::EnteredSearching:
                eventType = TriggerType::EnteredSearching;
                break;
            case CombatManager::CombatStateTransition::ExitedSearching:
                eventType = TriggerType::ExitedSearching;
                break;
            default:
                return;
        }

        ProcessValueRulesForEvent(eventType, event.actor, event.target, nullptr);
    }

    void TickValues() {
        std::lock_guard lock(valuesMutex);

        if (RE::UI::GetSingleton()->GameIsPaused()) {
            return;
        }

        // Seconds the game clock moved beyond this tick's own second (a Wait/Sleep/fast travel), in real-second
        // equivalents (hours * 3600 / timescale), so Every(N) rules decay as if those seconds had really passed.
        std::uint32_t tickSeconds = 1;

        if (auto* calendar = RE::Calendar::GetSingleton()) {
            const float hours = calendar->GetHoursPassed();
            const float timescale = calendar->GetTimescale();

            if (lastHoursPassed >= 0.0f && timescale > 0.0f && hours > lastHoursPassed) {
                const float elapsed = (hours - lastHoursPassed) * 3600.0f / timescale;

                if (elapsed > kClockJumpSeconds) {
                    tickSeconds += static_cast<std::uint32_t>(elapsed - 1.0f);

                    logger::debug("Game clock jumped {:.0f} s (equivalent): catching up Every(N) rules", elapsed);
                }
            }

            lastHoursPassed = hours;
        }

        for (auto& [formID, perActorStates] : actorStates) {
            auto* actor = RE::TESForm::LookupByID<RE::Actor>(formID);

            if (!actor) {
                continue;
            }

            for (std::size_t valueIndex = 0; valueIndex < values.size() && valueIndex < perActorStates.size();
                 valueIndex++) {
                const auto& value = values[valueIndex];
                auto& state = perActorStates[valueIndex];

                if (!state.initialized) {
                    continue;
                }

                for (std::size_t ruleIndex = 0; ruleIndex < value.rules.size(); ruleIndex++) {
                    const auto& rule = value.rules[ruleIndex];

                    if (rule.event != ValueEventType::Every) {
                        continue;
                    }

                                        state.everyCounters[ruleIndex] += tickSeconds;

                    const std::uint32_t every = (std::max)(1u, rule.everySeconds);
                    const std::uint32_t fires = state.everyCounters[ruleIndex] / every;

                    if (fires == 0) {
                        continue;
                    }

                    state.everyCounters[ruleIndex] %= every;

                    if (!EvaluateCondition(rule, actor)) {
                        continue;
                    }

                    // Each firing sees the previous one's result (ex: Toxicity's CurrentValue). Simulated here, and
                    // the net change applied ONCE below, so a long Wait doesn't dispatch an event per second.
                    float raw = state.rawValue;

                    for (std::uint32_t i = 0; i < fires; i++) {
                        EveryVariableContext context(actor, value, raw);
                        const float delta = Expression::Evaluate(rule.expression, context);

                        float next = (std::max)(value.minValue, raw + delta);

                        if (value.clampToMax) {
                            next = (std::min)(next, value.maxValue);
                        }

                        if (next == raw) {
                            break;
                        }

                        raw = next;
                    }

                    ModifyValue(actor, valueIndex, raw - state.rawValue);
                }
            }
        }
    }

}  // namespace

//
// Clears a (non-player) actor's Value state the moment it unloads --
// so an NPC's Adrenaline/Toxicity doesn't just keep accumulating
// forever in memory for every actor the player has ever crossed paths
// with. The player is never cleared this way (their reference is
// always "loaded" for our purposes).
//
// NOTE: assumes RE::TESObjectLoadedEvent is sourced from
// RE::ScriptEventSourceHolder in your CommonLibSSE-NG version, same
// as TESHitEvent/TESSpellCastEvent elsewhere in the project -- verify
// when compiling, alongside the AddSpell/AddPerk/AddKeyword calls above.
//
namespace {
    class ObjectLoadedSink : public RE::BSTEventSink<RE::TESObjectLoadedEvent> {
    public:
        RE::BSEventNotifyControl ProcessEvent(const RE::TESObjectLoadedEvent* event,
                                              RE::BSTEventSource<RE::TESObjectLoadedEvent>*) {
            std::lock_guard lock(valuesMutex);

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

            logger::info("Actor {:08X} unloaded, clearing its Value state", event->formID);

            actorStates.erase(it);

            return RE::BSEventNotifyControl::kContinue;
        }
    };

    ObjectLoadedSink g_objectLoadedSink;
}  // namespace

void ValueManager::RegisterListener(ValueChangeListener listener) { changeListeners.push_back(std::move(listener)); }

void ValueManager::RegisterThresholdListener(ValueThresholdListener listener) {
    thresholdListeners.push_back(std::move(listener));
}

void ValueManager::RegisterOverflowListener(ValueOverflowListener listener) {
    overflowListeners.push_back(std::move(listener));
}

void ValueManager::LoadValues() {
    std::lock_guard lock(valuesMutex);

    std::unordered_map<RE::FormID, std::unordered_map<std::string, float>> savedRawValues;

    for (const auto& [formID, perActor] : actorStates) {
        for (std::size_t i = 0; i < perActor.size() && i < values.size(); i++) {
            savedRawValues[formID][values[i].name] = perActor[i].rawValue;
        }
    }

    values.clear();
    valueIndexByName.clear();
    std::vector<ValueManager::ValueHUDInfo> newHudValues;
    actorStates.clear();

    for (auto& config : ConfigManager::GetMutableValues()) {
        //
        // Min/Max/Default are each a NumericValue now (literal or
        // Global:Name) -- resolve the Global once here and read the
        // actual number back with GetNumericValue, same pattern as
        // every other NumericValue field.
        //
        ConfigUtils::ResolveNumericValue(config.minValue);
        ConfigUtils::ResolveNumericValue(config.maxValue);
        ConfigUtils::ResolveNumericValue(config.defaultValue);

        float resolvedMin = ConfigUtils::GetNumericValue(config.minValue);
        float resolvedMax = ConfigUtils::GetNumericValue(config.maxValue);
        float resolvedDefault = ConfigUtils::GetNumericValue(config.defaultValue);

        ResolvedValue value;
        value.name = config.name;
        value.minValue = resolvedMin;
        value.maxValue = resolvedMax;
        value.defaultValue = resolvedDefault;
        value.hud = config.hud;
        value.hudName = config.hudName;
        value.hudValueColor = config.hudValueColor;
        value.hudBackgroundColor = config.hudBackgroundColor;
        value.hudIconColor = config.hudIconColor;
        value.iconPath = config.iconPath;

        if (!config.reflectOnGlobal.empty()) {
            value.resolvedReflectOnGlobal = FormUtils::LookupRef<RE::TESGlobal>(config.reflectOnGlobal);

            if (!value.resolvedReflectOnGlobal) {
                ConfigLog::Get()->warn("Value '{}': ReflectOnGlobal '{}' could not be resolved", config.name,
                                       config.reflectOnGlobal);
            }
        }

        value.clampToMax = config.clampToMax;

        if (!config.attackDamageMultiplier.empty()) {
            if (Expression::Compile(config.attackDamageMultiplier, value.attackDamageMultiplier)) {
                value.hasAttackDamageMultiplier = true;
            } else {
                ConfigLog::Get()->warn("Value '{}': invalid AttackDamageMultiplier expression -- ignored", config.name);
            }
        }

        if (config.hud) {
            ValueManager::ValueHUDInfo hudInfo;
            hudInfo.name = config.name;
            hudInfo.hudName = config.hudName.empty() ? config.name : config.hudName;
            hudInfo.hudValueColor = config.hudValueColor;
            hudInfo.hudBackgroundColor = config.hudBackgroundColor;
            hudInfo.hudIconColor = config.hudIconColor;
            hudInfo.iconPath = config.iconPath;
            hudInfo.minValue = resolvedMin;
            hudInfo.maxValue = resolvedMax;
            hudInfo.defaultValue = resolvedDefault;

            // HUDPersistenceMode=/HUDIconMode=/HUDDirection= are NumericValue codes (literal or
            // Global:Name("...")): resolve the Global once here, then turn the code into the word
            // the JS side expects. Like CostAV=, the Global's value is snapshotted at (re)load.
            ConfigUtils::ResolveNumericValue(config.hudPersistenceMode);
            ConfigUtils::ResolveNumericValue(config.hudIconMode);
            ConfigUtils::ResolveNumericValue(config.hudDirection);

            hudInfo.persistenceMode =
                ConfigUtils::HUDPersistenceModeFromCode(ConfigUtils::GetNumericValue(config.hudPersistenceMode));
            hudInfo.iconMode = ConfigUtils::HUDIconModeFromCode(ConfigUtils::GetNumericValue(config.hudIconMode));
            hudInfo.direction = ConfigUtils::HUDDirectionFromCode(ConfigUtils::GetNumericValue(config.hudDirection));

            ConfigUtils::ResolveNumericValue(config.hudPositionX);
            ConfigUtils::ResolveNumericValue(config.hudPositionY);
            ConfigUtils::ResolveNumericValue(config.hudScale);

            hudInfo.positionX = ConfigUtils::GetNumericValue(config.hudPositionX);
            hudInfo.positionY = ConfigUtils::GetNumericValue(config.hudPositionY);
            hudInfo.scale = ConfigUtils::GetNumericValue(config.hudScale);

            if (config.hasHudGlow) {
                ConfigUtils::ResolveNumericValue(config.hudGlowMin);
                ConfigUtils::ResolveNumericValue(config.hudGlowMax);

                hudInfo.hasGlow = true;
                hudInfo.glowMin = ConfigUtils::GetNumericValue(config.hudGlowMin);
                hudInfo.glowMax = ConfigUtils::GetNumericValue(config.hudGlowMax);
                hudInfo.glowColor = config.hudGlowColor;
            }

            newHudValues.push_back(std::move(hudInfo));
        }

        for (const auto& rawRule : config.rules) {
            ResolvedRule rule;
            rule.event = rawRule.event;
            rule.triggerType = rawRule.triggerType;
            rule.eventArg = rawRule.eventArg;
            rule.condition = rawRule.condition;

            if ((rule.event == ValueEventType::DrinkPotion || rule.event == ValueEventType::Poisoned) &&
                !rawRule.eventArg.empty()) {
                std::stringstream ss(rawRule.eventArg);
                std::string token;

                while (std::getline(ss, token, ',')) {
                    token.erase(0, token.find_first_not_of(" \t"));
                    token.erase(token.find_last_not_of(" \t") + 1);

                    if (token.empty()) continue;

                    PotionFilterEntry entry;

                    if (token[0] == '!') {
                        entry.negate = true;
                        token.erase(0, 1);
                    }

                    auto colon = token.find(':');
                    std::string prefix = colon == std::string::npos ? "" : token.substr(0, colon);
                    std::string id = colon == std::string::npos ? "" : token.substr(colon + 1);

                    if (prefix == "Potion") {
                        entry.kind = PotionFilterKind::Potion;
                        entry.form = FormUtils::LookupRef<RE::AlchemyItem>(id);
                    } else if (prefix == "Keyword") {
                        entry.kind = PotionFilterKind::Keyword;
                        entry.form = FormUtils::LookupRef<RE::BGSKeyword>(id);
                    } else if (prefix == "Plugin") {
                        entry.kind = PotionFilterKind::Plugin;
                        entry.plugin = id;
                    } else {
                        ConfigLog::Get()->error(
                            "Value '{}': invalid DrinkPotion filter '{}' (expected Potion:/Keyword:/Plugin:)",
                            config.name, token);
                        continue;
                    }

                    if (prefix != "Plugin" && !entry.form) {
                        ConfigLog::Get()->warn("Value '{}': DrinkPotion filter '{}' could not be resolved", config.name,
                                               token);
                    }

                    rule.potionFilter.push_back(std::move(entry));
                }
            }

            for (const auto& rawCondition : rawRule.conditions) {
                ResolvedCondition condition;
                condition.negate = rawCondition.negate;

                const auto& name = rawCondition.name;
                const auto& arg = rawCondition.arg;

                if (name == "NotInCombat") {
                    condition.type = ConditionType::NotInCombat;
                } else if (name == "InCombat") {
                    condition.type = ConditionType::InCombat;
                } else if (name == "HasMagicEffect") {
                    condition.type = ConditionType::HasMagicEffect;
                    condition.form = FormUtils::LookupRef<RE::EffectSetting>(arg);

                    if (!condition.form) {
                        ConfigLog::Get()->warn(
                            "Value '{}': could not resolve Magic Effect '{}' for Condition=, rule will never apply",
                            value.name, arg);
                    }
                } else if (name == "HasMagicEffectKeyword") {
                    condition.type = ConditionType::HasMagicEffectKeyword;
                    condition.form = FormUtils::LookupRef<RE::BGSKeyword>(arg);

                    if (!condition.form) {
                        ConfigLog::Get()->warn(
                            "Value '{}': could not resolve Keyword '{}' for Condition=HasMagicEffectKeyword, rule "
                            "will never apply",
                            value.name, arg);
                    }
                } else if (name == "HasKeyword") {
                    condition.type = ConditionType::HasKeyword;
                    condition.form = FormUtils::LookupRef<RE::BGSKeyword>(arg);

                    if (!condition.form) {
                        ConfigLog::Get()->warn(
                            "Value '{}': could not resolve Keyword '{}' for Condition=, rule will never apply",
                            value.name, arg);
                    }
                } else if (name == "IsRace") {
                    condition.type = ConditionType::IsRace;
                    condition.form = FormUtils::LookupRef<RE::TESRace>(arg);

                    if (!condition.form) {
                        ConfigLog::Get()->warn(
                            "Value '{}': could not resolve Race '{}' for Condition=, rule will never apply", value.name,
                            arg);
                    }
                } else {
                    condition.type = ConditionType::Unknown;

                    ConfigLog::Get()->warn("Value '{}': unknown condition '{}', rule will never apply", value.name,
                                           name);
                }

                rule.conditions.push_back(condition);
            }

            if (!Expression::Compile(rawRule.expression, rule.expression)) {
                ConfigLog::Get()->warn("Value '{}': dropping a Rule with an invalid expression", config.name);
                continue;
            }

            if (rule.event == ValueEventType::Every) {
                try {
                    rule.everySeconds = static_cast<std::uint32_t>(std::stoul(rawRule.eventArg));
                } catch (...) {
                    ConfigLog::Get()->error("Value '{}': invalid Every(...) interval '{}', defaulting to 1 second",
                                            config.name, rawRule.eventArg);
                    rule.everySeconds = 1;
                }

                if (rule.everySeconds == 0) {
                    rule.everySeconds = 1;
                }
            }

            value.rules.push_back(std::move(rule));
        }

        for (auto& rawThreshold : config.thresholds) {
            ResolvedThreshold threshold;

            ConfigUtils::ResolveNumericValue(rawThreshold.minValue);
            ConfigUtils::ResolveNumericValue(rawThreshold.maxValue);

            threshold.minValue = ConfigUtils::GetNumericValue(rawThreshold.minValue);
            threshold.maxValue = ConfigUtils::GetNumericValue(rawThreshold.maxValue);

            bool hasPerkEffect = false;
            bool hasSpellEffect = false;

            for (const auto& rawName : rawThreshold.effectNames) {
                SpellUtils::ResolvedEffect effect;

                if (!SpellUtils::ResolveEffect(rawName, "Value '" + config.name + "'", effect)) {
                    continue;
                }

                if (effect.kind == SpellUtils::EffectKind::Perk) {
                    hasPerkEffect = true;
                } else if (effect.kind == SpellUtils::EffectKind::Spell) {
                    hasSpellEffect = true;
                }

                threshold.effectLabels.push_back(effect.label);
                value.effectsByLabel[effect.label] = effect;
            }

            //
            // Heuristic only -- we have no way to know whether a CK
            // Perk actually gates itself on a HasSpell Condition
            // against one of this Threshold's Spells (that's set up
            // entirely on the CK side). This just flags the common
            // mistake of forgetting the marker Spell= entry entirely,
            // which would leave a NPC-facing Perk permanently active
            // for every actor sharing that base once any one of them
            // enters this range.
            //
            if (hasPerkEffect && !hasSpellEffect) {
                ConfigLog::Get()->warn(
                    "Value '{}': Threshold {}-{} has a Perk effect but no Spell effect in the same range -- if "
                    "that Perk is meant for NPCs (not just the player), it needs a marker Spell= in this same "
                    "Threshold and a HasSpell Condition on the Perk's Entry Point in the CK, or it will stay "
                    "permanently active for every actor sharing that NPC's base once any of them enters this range",
                    config.name, threshold.minValue, threshold.maxValue);
            }

            value.thresholds.push_back(std::move(threshold));
        }

        for (const auto& rawName : config.overflowEffects) {
            ResolvedOverflowDamage damage;

            if (TryParseOverflowDamage(rawName, damage)) {
                if (!damage.hasDamage) {
                    continue;
                }

                if (value.overflowDamage.hasDamage) {
                    ConfigLog::Get()->warn("Value '{}': multiple Overflow damage entries found, keeping only the first",
                                           config.name);
                } else {
                    value.overflowDamage = std::move(damage);
                }

                continue;
            }

            SpellUtils::ResolvedEffect effect;

            if (!SpellUtils::ResolveEffect(rawName, "Value '" + config.name + "'", effect)) {
                continue;
            }

            value.overflowEffectLabels.push_back(effect.label);
            value.effectsByLabel[effect.label] = effect;
        }

        std::size_t index = values.size();
        valueIndexByName[value.name] = index;

        ConfigLog::Get()->info("Value '{}' resolved ({} rule(s), {} threshold range(s))", config.name,
                               value.rules.size(), value.thresholds.size());

        values.push_back(std::move(value));
    }

    for (const auto& [formID, perValue] : savedRawValues) {
        auto* actor = RE::TESForm::LookupByID<RE::Actor>(formID);

        if (!actor) {
            continue;
        }

        for (const auto& [name, rawValue] : perValue) {
            auto nameIt = valueIndexByName.find(name);

            if (nameIt == valueIndexByName.end()) {
                continue;
            }

            auto& state = GetOrCreateState(actor, nameIt->second);
            state.rawValue = rawValue;

            RecalculateThresholdsAndOverflow(actor, values[nameIt->second], state);
        }
    }

    auto* player = RE::PlayerCharacter::GetSingleton();

    for (auto& value : values) {
        if (value.resolvedReflectOnGlobal && player) {
            value.resolvedReflectOnGlobal->value = ValueManager::GetValue(player, value.name);
        }
    }

    ConfigLog::Get()->info("Loaded {} value(s)", values.size());

    {
        std::lock_guard hudLock(hudMutex);

        hudValues = std::move(newHudValues);
    }
}

//
// CombatManager damage modifier: for every Value of the ATTACKER with an
// AttackDamageMultiplier=, scales the hit's health damage by that
// expression's result. Reads the actor's state without creating it --
// an actor that never touched the Value just uses the Value's default.
//
static float OnAttackDamageForValues(RE::Actor* attacker, RE::Actor*, float damage) {
    std::lock_guard lock(valuesMutex);

    if (!attacker) {
        return damage;
    }

    auto actorIt = actorStates.find(attacker->GetFormID());

    for (std::size_t valueIndex = 0; valueIndex < values.size(); ++valueIndex) {
        const auto& value = values[valueIndex];

        if (!value.hasAttackDamageMultiplier) {
            continue;
        }

        float raw = value.defaultValue;

        if (actorIt != actorStates.end() && valueIndex < actorIt->second.size() &&
            actorIt->second[valueIndex].initialized) {
            raw = actorIt->second[valueIndex].rawValue;
        }

        float effective = std::clamp(raw, value.minValue, value.maxValue);

        AttackDamageContext context(attacker, value, effective, damage);

        float multiplier = Expression::Evaluate(value.attackDamageMultiplier, context);

        damage *= std::max(0.0f, multiplier);
    }

    return damage;
}

void ValueManager::Install() {
    static bool installed = false;

    if (installed) {
        logger::warn("Value Manager already installed!");
        return;
    }

    installed = true;

    // Registers every possible listener type unconditionally, exactly once, ever: deliberately not gated by whether the
    // currently-loaded Values use each event type (a type absent on first load could otherwise never start firing
    // later, ex: a future .ini hot-reload adding a Rule= of a previously-unused type, since this only ever runs once).
    // The cost is a callback that finds no matching rule and does nothing: negligible next to the alternative.
    CombatManager::RegisterListener(OnCombatHitForValues);
    CombatManager::RegisterDamageModifier(OnAttackDamageForValues);
    CombatManager::RegisterCombatStateListener(OnCombatStateForValues);
    MagicManager::RegisterSpellCastListener(OnSpellCastForValues);
    MagicManager::RegisterMagicEffectListener(OnMagicEffectApplyForValues);

    AlchemyManager::RegisterListener([](const AlchemyManager::DrinkPotionEvent& event) {
        OnDrinkPotion(event.actor, event.potion, event.magnitude, event.duration, event.goldValue);
    });

    AlchemyManager::RegisterPoisonedListener([](const AlchemyManager::PoisonedEvent& event) {
        OnPoisoned(event.victim, event.poison, event.magnitude, event.duration, event.goldValue);
    });

    SchedulerManager::RegisterTask("ValueManagerTick", TickValues, std::chrono::seconds(1), true);

    auto source = RE::ScriptEventSourceHolder::GetSingleton();

    if (source) {
        source->AddEventSink<RE::TESObjectLoadedEvent>(&g_objectLoadedSink);
    }

    logger::info("Value Manager installed");
}

void ValueManager::OnDrinkPotion(RE::Actor* actor, RE::AlchemyItem* potion, float magnitude, float duration,
                                 std::int32_t goldValue) {
    std::lock_guard lock(valuesMutex);

    if (!actor) {
        return;
    }

    for (std::size_t valueIndex = 0; valueIndex < values.size(); valueIndex++) {
        const auto& value = values[valueIndex];

        for (const auto& rule : value.rules) {
            if (rule.event != ValueEventType::DrinkPotion) {
                continue;
            }

            if (!PotionMatchesFilter(rule.potionFilter, potion)) {
                continue;
            }

            if (!EvaluateCondition(rule, actor)) {
                continue;
            }

            auto& state = GetOrCreateState(actor, valueIndex);

            DrinkPotionVariableContext context(actor, value, state.rawValue, magnitude, duration,
                                               static_cast<float>(goldValue), potion);
            float delta = Expression::Evaluate(rule.expression, context);

            ModifyValue(actor, valueIndex, delta);
        }
    }
}

void ValueManager::OnPoisoned(RE::Actor* victim, RE::AlchemyItem* poison, float magnitude, float duration,
                              std::int32_t goldValue) {
    std::lock_guard lock(valuesMutex);

    if (!victim || !poison) {
        return;
    }

    for (std::size_t valueIndex = 0; valueIndex < values.size(); valueIndex++) {
        const auto& value = values[valueIndex];

        for (const auto& rule : value.rules) {
            if (rule.event != ValueEventType::Poisoned) {
                continue;
            }

            if (!PotionMatchesFilter(rule.potionFilter, poison)) {
                continue;
            }

            if (!EvaluateCondition(rule, victim)) {
                continue;
            }

            auto& state = GetOrCreateState(victim, valueIndex);

                        DrinkPotionVariableContext context(victim, value, state.rawValue, magnitude, duration,
                                               static_cast<float>(goldValue), poison);
            float delta = Expression::Evaluate(rule.expression, context);

            ModifyValue(victim, valueIndex, delta);
        }
    }
}

float ValueManager::GetValue(RE::Actor* actor, const std::string& valueName) {
    std::lock_guard lock(valuesMutex);

    if (!actor) {
        return 0.0f;
    }

    auto nameIt = valueIndexByName.find(valueName);

    if (nameIt == valueIndexByName.end()) {
        return 0.0f;
    }

    std::size_t valueIndex = nameIt->second;
    const auto& value = values[valueIndex];

    auto actorIt = actorStates.find(actor->GetFormID());

    if (actorIt == actorStates.end() || valueIndex >= actorIt->second.size() ||
        !actorIt->second[valueIndex].initialized) {
        return value.defaultValue;
    }

    return std::clamp(actorIt->second[valueIndex].rawValue, value.minValue, value.maxValue);
}

float ValueManager::GetValuePercent(RE::Actor* actor, const std::string& valueName) {
    std::lock_guard lock(valuesMutex);

    if (!actor) {
        return 0.0f;
    }

    auto nameIt = valueIndexByName.find(valueName);

    if (nameIt == valueIndexByName.end()) {
        return 0.0f;
    }

    const auto& value = values[nameIt->second];

    if (value.maxValue == value.minValue) {
        return 0.0f;
    }

    float current = GetValue(actor, valueName);

    return (current - value.minValue) / (value.maxValue - value.minValue) * 100.0f;
}

void ValueManager::SetValue(RE::Actor* actor, const std::string& valueName, float newValue) {
    std::lock_guard lock(valuesMutex);

    if (!actor) {
        return;
    }

    auto nameIt = valueIndexByName.find(valueName);

    if (nameIt == valueIndexByName.end()) {
        logger::warn("SetValue: unknown value '{}'", valueName);
        return;
    }

    std::size_t valueIndex = nameIt->second;
    auto& state = GetOrCreateState(actor, valueIndex);

    ModifyValue(actor, valueIndex, newValue - state.rawValue);
}

void ValueManager::Save(SKSE::SerializationInterface* serialization, std::uint32_t recordType, std::uint32_t version) {
    std::lock_guard lock(valuesMutex);

    if (!serialization->OpenRecord(recordType, version)) {
        return;
    }

    std::uint32_t actorCount = static_cast<std::uint32_t>(actorStates.size());

    SerializationUtils::Write(serialization, actorCount);

    for (const auto& [formID, perActorStates] : actorStates) {
        SerializationUtils::Write(serialization, formID);

        std::uint32_t valueCount = 0;

        for (std::size_t i = 0; i < values.size() && i < perActorStates.size(); i++) {
            if (perActorStates[i].initialized) {
                valueCount++;
            }
        }

        SerializationUtils::Write(serialization, valueCount);

        for (std::size_t i = 0; i < values.size() && i < perActorStates.size(); i++) {
            if (!perActorStates[i].initialized) {
                continue;
            }

            SerializationUtils::WriteString(serialization, values[i].name);
            SerializationUtils::Write(serialization, perActorStates[i].rawValue);
        }
    }

    logger::info("Saved Values for {} actor(s)", actorCount);
}

void ValueManager::Load(SKSE::SerializationInterface* serialization, std::uint32_t /*version*/) {
    std::lock_guard lock(valuesMutex);

    std::uint32_t actorCount = 0;

    SerializationUtils::Read(serialization, actorCount);

    std::uint32_t restoredActors = 0;

    for (std::uint32_t a = 0; a < actorCount; a++) {
        RE::FormID savedFormID = 0;

        SerializationUtils::Read(serialization, savedFormID);

        std::uint32_t valueCount = 0;

        SerializationUtils::Read(serialization, valueCount);

        //
        // Read this actor's whole block into locals first, no matter
        // what -- if the FormID fails to resolve below, we still need
        // to have consumed exactly this many bytes so the next actor's
        // block in the stream stays aligned.
        //
        std::vector<std::pair<std::string, float>> entries;
        entries.reserve(valueCount);

        for (std::uint32_t i = 0; i < valueCount; i++) {
            std::string name;
            float rawValue = 0.0f;

            SerializationUtils::ReadString(serialization, name);
            SerializationUtils::Read(serialization, rawValue);

            entries.emplace_back(std::move(name), rawValue);
        }

        //
        // Actor references need ResolveFormID (not a direct LookupByID
        // on the saved FormID) -- load order/plugin changes between
        // saves can shift a reference's FormID, and this is SKSE's
        // sanctioned way to remap it. Static forms elsewhere in this
        // codebase sidestep this by storing plugin+local ID instead,
        // but that scheme doesn't apply to actor references.
        //
        RE::FormID resolvedFormID = 0;

        if (!serialization->ResolveFormID(savedFormID, resolvedFormID)) {
            logger::warn("Could not resolve saved actor FormID {:08X}, dropping its Value state", savedFormID);
            continue;
        }

        auto* actor = RE::TESForm::LookupByID<RE::Actor>(resolvedFormID);

        if (!actor) {
            logger::warn("Saved actor {:08X} no longer exists, dropping its Value state", resolvedFormID);
            continue;
        }

        for (const auto& [name, rawValue] : entries) {
            auto nameIt = valueIndexByName.find(name);

            if (nameIt == valueIndexByName.end()) {
                logger::warn("Loaded save data for unknown value '{}', ignoring", name);
                continue;
            }

            auto& state = GetOrCreateState(actor, nameIt->second);
            state.rawValue = rawValue;

            RecalculateThresholdsAndOverflow(actor, values[nameIt->second], state);
        }

        restoredActors++;
    }

    logger::info("Loaded Values for {} actor(s)", restoredActors);
}

void ValueManager::ClearRuntimeState() {
    std::lock_guard lock(valuesMutex);

    actorStates.clear();
    lastHoursPassed = -1.0f;
}

void ValueManager::RegisterHUDListener(ValueHUDListener listener) { hudListeners.push_back(std::move(listener)); }

void ValueManager::RefreshHUD() {
    // LoadValues() (run by every ReloadConfig()) already rebuilt hudValues with the Globals' current values, but the
    // HUD view only learns the layout once, at registerValueBar() time. So this simply re-pushes every HUD Value to the
    // listeners. Called by ReloadConfig() right after LoadValues(): i.e. when the Settings Menu commits on close (or
    // on an UpdateNow= option), never per tick. Listeners run with no lock held.
    std::vector<ValueHUDInfo> snapshot = GetHUDValues();

    for (const auto& info : snapshot) {
        for (auto& listener : hudListeners) {
            listener(info);
        }
    }
}

std::vector<ValueManager::ValueHUDInfo> ValueManager::GetHUDValues() {
    std::lock_guard lock(hudMutex);

    return hudValues;
}

bool ValueManager::Exists(const std::string& valueName) {
    std::lock_guard lock(valuesMutex);

    return valueIndexByName.find(valueName) != valueIndexByName.end();
}