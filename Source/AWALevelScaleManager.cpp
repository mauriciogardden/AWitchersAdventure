#include "AWALevelScaleManager.h"

#include <algorithm>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "AWACombatManager.h"
#include "AWAConfigManager.h"
#include "AWAConfigUtils.h"
#include "AWAExpressionUtils.h"
#include "AWAFormUtils.h"
#include "AWASpellUtils.h"
#include "AWATriggerManager.h"

namespace logger = SKSE::log;

namespace {
    struct ResolvedTier {
        float minValue = 0.0f;
        float maxValue = 0.0f;
        std::vector<std::string> labels;
    };

    struct ResolvedScale {
        std::string name;
        TriggerManager::ActorFilter filter;  // null = no Filters= (every actor)
        std::vector<ResolvedTier> tiers;
        std::unordered_map<std::string, SpellUtils::ResolvedEffect> effectsByLabel;
        bool hasAttackDamageMultiplier = false;
        Expression::CompiledExpression attackDamageMultiplier;

        // MagnitudeEffect=: the highest magnitude among these effects active on the attacker is the variable
        // EffectMagnitude of AttackDamageMultiplier=.
        std::vector<RE::EffectSetting*> magnitudeEffects;
    };

    std::vector<ResolvedScale> scales;
    std::mutex scalesMutex;

    // The highest active magnitude among 'effects' on 'actor' (0 if none is active).
    float ActiveEffectMagnitude(RE::Actor* actor, const std::vector<RE::EffectSetting*>& effects) {
        if (effects.empty()) {
            return 0.0f;
        }

        auto* magicTarget = actor ? actor->AsMagicTarget() : nullptr;
        auto* list = magicTarget ? magicTarget->GetActiveEffectList() : nullptr;

        float best = 0.0f;

        if (!list) {
            return best;
        }

        for (auto* activeEffect : *list) {
            if (!activeEffect ||
                activeEffect->flags.any(RE::ActiveEffect::Flag::kInactive, RE::ActiveEffect::Flag::kDispelled)) {
                continue;
            }

            if (std::find(effects.begin(), effects.end(), activeEffect->GetBaseObject()) != effects.end()) {
                best = (std::max)(best, activeEffect->magnitude);
            }
        }

        return best;
    }

    void Apply(RE::Actor* actor) {
        if (!actor || actor->IsPlayerRef() || actor->IsDead()) return;

        const float level = static_cast<float>(actor->GetLevel());

        std::lock_guard lock(scalesMutex);

        for (const auto& scale : scales) {
            if (!TriggerManager::ActorMatchesFilter(actor, scale.filter)) continue;

            const ResolvedTier* active = nullptr;
            for (const auto& tier : scale.tiers) {
                if (level >= tier.minValue && level <= tier.maxValue) {
                    active = &tier;
                    break;
                }
            }

            // Idempotente: tira tudo que não é da faixa atual e (re)aplica a atual.
            for (const auto& [label, effect] : scale.effectsByLabel) {
                const bool wanted =
                    active && std::find(active->labels.begin(), active->labels.end(), label) != active->labels.end();
                SpellUtils::ApplyOrRemoveEffect(actor, effect, false);
                if (wanted) SpellUtils::ApplyOrRemoveEffect(actor, effect, true);
            }
        }
    }

    class LoadedSink : public RE::BSTEventSink<RE::TESObjectLoadedEvent> {
    public:
        RE::BSEventNotifyControl ProcessEvent(const RE::TESObjectLoadedEvent* event,
                                              RE::BSTEventSource<RE::TESObjectLoadedEvent>*) override {
            if (event && event->loaded) {
                if (auto* actor = RE::TESForm::LookupByID<RE::Actor>(event->formID)) Apply(actor);
            }
            return RE::BSEventNotifyControl::kContinue;
        }
    };

    LoadedSink g_sink;

    class AttackDamageContext : public Expression::IVariableContext {
    public:
        AttackDamageContext(RE::Actor* attacker, float damage, float effectMagnitude)
            : attacker_(attacker), damage_(damage), effectMagnitude_(effectMagnitude) {}

        bool GetVariable(const std::string& name, float& outValue) const override {
            if (name == "Level") {
                outValue = static_cast<float>(attacker_->GetLevel());
                return true;
            }

            if (name == "Damage") {
                outValue = damage_;
                return true;
            }

            if (name == "EffectMagnitude") {
                outValue = effectMagnitude_;
                return true;
            }

            return false;
        }

    private:
        RE::Actor* attacker_;
        float damage_;
        float effectMagnitude_;
    };

    // CombatManager damage modifier: only the ATTACKER matching a scale's Filters= gets that scale's multiplier.
    // The player is skipped only by a scale WITHOUT Filters= (which would otherwise scale everyone, the player
    // included); with a Filters= the player is a regular candidate (ex: a potion's effect on the player).
    float OnAttackDamage(RE::Actor* attacker, RE::Actor*, float damage) {
        if (!attacker) {
            return damage;
        }

        const bool isPlayer = attacker->IsPlayerRef();

        std::lock_guard lock(scalesMutex);

        for (const auto& scale : scales) {
            if (!scale.hasAttackDamageMultiplier) {
                continue;
            }

            if (isPlayer && !scale.filter) {
                continue;
            }

            if (!TriggerManager::ActorMatchesFilter(attacker, scale.filter)) {
                continue;
            }

            AttackDamageContext context(attacker, damage, ActiveEffectMagnitude(attacker, scale.magnitudeEffects));

            damage *= (std::max)(0.0f, Expression::Evaluate(scale.attackDamageMultiplier, context));
        }

        return damage;
    }
}

void LevelScaleManager::Load() {
    std::lock_guard lock(scalesMutex);
    scales.clear();

    for (auto& cfg : ConfigManager::GetMutableLevelScales()) {
        ResolvedScale scale;
        scale.name = cfg.name;
        const std::string ctx = "LevelScale '" + cfg.name + "'";

        if (cfg.filters.formGroups.empty()) {
            logger::warn("{}: no Filters= set, it will apply to EVERY actor that loads", ctx);
        } else {
            scale.filter = TriggerManager::BuildActorFilter(cfg.filters, cfg.name, "LevelScale");

            if (!scale.filter) {
                logger::error("{}: Filters= could not be resolved, skipping this scale", ctx);
                continue;  // a null filter would match everyone
            }
        }

        for (const auto& name : cfg.magnitudeEffects) {
            if (auto* effect = FormUtils::LookupRef<RE::EffectSetting>(name)) {
                scale.magnitudeEffects.push_back(effect);
            } else {
                logger::warn("{}: MagnitudeEffect '{}' not found", ctx, name);
            }
        }

        if (!cfg.attackDamageMultiplier.empty()) {
            if (Expression::Compile(cfg.attackDamageMultiplier, scale.attackDamageMultiplier)) {
                scale.hasAttackDamageMultiplier = true;
            } else {
                logger::warn("{}: invalid AttackDamageMultiplier expression -- ignored", ctx);
            }
        }

        for (auto raw : cfg.thresholds) {
            ConfigUtils::ResolveNumericValue(raw.minValue);
            ConfigUtils::ResolveNumericValue(raw.maxValue);

            ResolvedTier tier;
            tier.minValue = ConfigUtils::GetNumericValue(raw.minValue);
            tier.maxValue = ConfigUtils::GetNumericValue(raw.maxValue);

            for (const auto& rawName : raw.effectNames) {
                SpellUtils::ResolvedEffect effect;
                if (!SpellUtils::ResolveEffect(rawName, ctx, effect)) continue;
                tier.labels.push_back(effect.label);
                scale.effectsByLabel[effect.label] = effect;
            }
            scale.tiers.push_back(std::move(tier));
        }

        scales.push_back(std::move(scale));
    }

    logger::info("Loaded {} level scale(s)", scales.size());
}

void LevelScaleManager::Install() {
    static bool installed = false;

    if (installed) {
        return;
    }

    installed = true;

    if (auto* src = RE::ScriptEventSourceHolder::GetSingleton()) {
        src->AddEventSink<RE::TESObjectLoadedEvent>(&g_sink);
        CombatManager::RegisterDamageModifier(OnAttackDamage);
    }
}