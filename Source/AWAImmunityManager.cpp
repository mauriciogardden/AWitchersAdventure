#include "AWAImmunityManager.h"

#include <algorithm>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "AWAConfigLog.h"
#include "AWAConfigManager.h"
#include "AWAConfigUtils.h"
#include "AWAMagicManager.h"
#include "AWASerializationUtils.h"
#include "AWATriggerManager.h"

namespace logger = SKSE::log;

namespace {
    struct ResolvedImmunity {
        std::string name;

        std::vector<RE::ActorValue> avs;
        bool allAVs = false;

        bool blockDecrease = true;
        bool blockIncrease = false;
        bool blockAll = true;

        // Bit per DamageType; 0 = any.
        std::uint32_t damageMask = 0;

        // Canonical names of the immunities applied/removed together with this one.
        std::vector<std::string> includes;

        // 100 = blocks everything, 0 = nothing, negative = AMPLIFIES (-50 = +50% of the delta).
        NumericValue percentBlocked;

        // Auto=true: applies to every actor with no Apply() call (the holder/source conditions decide). Not saved.
        bool autoApply = false;

        // EffectHasKeyword= (any of them) / EffectHasNotKeyword= (none of them), checked on the magic effect behind
        // the delta. A delta with no effect (weapon hit, script) fails EffectHasKeyword= and passes
        // EffectHasNotKeyword=.
        std::vector<RE::BGSKeyword*> effectHas;
        std::vector<RE::BGSKeyword*> effectHasNot;

        // Null = no condition.
        TriggerManager::ActorFilter holder;
        TriggerManager::ActorFilter source;
    };

    using ResolvedPtr = std::shared_ptr<const ResolvedImmunity>;

    std::mutex stateMutex;
    std::vector<ResolvedPtr> resolved;

    // The Auto= subset of 'resolved', so the hook doesn't walk every rule for actors with nothing applied.
    std::vector<ResolvedPtr> autoRules;

    // actor FormID -> immunity name -> reference count (explicit Apply only).
    std::unordered_map<RE::FormID, std::unordered_map<std::string, std::uint32_t>> active;

    bool HasAnyCondition(const TriggerActorConditions& conditions) {
        return !conditions.formGroups.empty() || !conditions.notFormNames.empty() || conditions.hasMinLevel ||
               !conditions.skillLevelConditions.empty() || !conditions.vanillaValueConditions.empty() ||
               conditions.shouldBeBlocking || conditions.shouldNotBeBlocking;
    }

    std::uint32_t DamageTypeBit(ImmunityManager::DamageType type) { return 1u << static_cast<std::uint32_t>(type); }

    bool AppliesToDelta(const ResolvedImmunity& immunity, RE::ActorValue av, bool deltaIsNegative) {
        if (!(deltaIsNegative ? immunity.blockDecrease : immunity.blockIncrease)) {
            return false;
        }

        return immunity.allAVs || std::find(immunity.avs.begin(), immunity.avs.end(), av) != immunity.avs.end();
    }

    ResolvedPtr FindResolved(const std::string& name) {
        for (const auto& immunity : resolved) {
            if (ConfigUtils::KeyEquals(immunity->name, name)) {
                return immunity;
            }
        }

        return nullptr;
    }

    // Filters are evaluated outside stateMutex: they can reach other managers (ex: a Value: term).
    // A rule that stands for a RESISTANCE: a percentage reduction (BlockAll=false), with or without a DamageType=
    // (ex: a monster's fire resistance, or a creature type's flat 80%). A real immunity (BlockAll=true) isn't one, and
    // neither is a vulnerability (negative PercentBlocked): IgnoreResistance= must not lift that.
    bool ActsAsResistance(const ResolvedImmunity& immunity) {
        return !immunity.blockAll && ConfigUtils::GetNumericValue(immunity.percentBlocked) >= 0.0f;
    }

    bool EffectMatches(const ResolvedImmunity& immunity, const RE::EffectSetting* effect) {
        if (immunity.effectHas.empty() && immunity.effectHasNot.empty()) {
            return true;
        }

        if (!effect) {
            return immunity.effectHas.empty();
        }

        if (!immunity.effectHas.empty() &&
            std::none_of(immunity.effectHas.begin(), immunity.effectHas.end(),
                         [&](RE::BGSKeyword* keyword) { return effect->HasKeyword(keyword); })) {
            return false;
        }

        return std::none_of(immunity.effectHasNot.begin(), immunity.effectHasNot.end(),
                            [&](RE::BGSKeyword* keyword) { return effect->HasKeyword(keyword); });
    }

    float Evaluate(RE::Actor* target, RE::Actor* source, bool assumeFromOther, RE::ActorValue av, bool deltaIsNegative,
                   ImmunityManager::DamageType type, const RE::EffectSetting* effect) {
        if (!target) {
            return 1.0f;
        }

        std::vector<ResolvedPtr> candidates;

        {
            std::lock_guard lock(stateMutex);

            // Most actors have nothing applied: leave before looking at the rules (Auto= rules aside).
            const auto activeIt = active.find(target->GetFormID());
            const bool hasActive = activeIt != active.end();

            if (!hasActive && autoRules.empty()) {
                return 1.0f;
            }

            if (hasActive) {
                for (const auto& immunity : resolved) {
                    // An Auto= rule is added below: skip it here so an explicit Apply() doesn't count it twice.
                    if (!immunity->autoApply && AppliesToDelta(*immunity, av, deltaIsNegative) &&
                        activeIt->second.contains(immunity->name)) {
                        candidates.push_back(immunity);
                    }
                }
            }

            for (const auto& immunity : autoRules) {
                if (AppliesToDelta(*immunity, av, deltaIsNegative)) {
                    candidates.push_back(immunity);
                }
            }
        }

        if (candidates.empty()) {
            return 1.0f;
        }

        const bool fromOther = assumeFromOther || (source && source != target);

        // IgnoreResistance=: asked only when a resistance-like rule could be skipped (the check evaluates conditions).
        const bool ignoreResistance =
            effect && source && source != target &&
            std::any_of(candidates.begin(), candidates.end(),
                        [](const ResolvedPtr& immunity) { return ActsAsResistance(*immunity); }) &&
            MagicManager::IgnoresResistance(effect, source);

        if (effect && source && source != target) {
            logger::debug("Immunity: '{}' ({:08X}) from {:08X} on {:08X}: ignoreResistance={} ({} candidate rule(s))",
                          effect->GetFormEditorID(), effect->GetFormID(), source->GetFormID(), target->GetFormID(),
                          ignoreResistance, candidates.size());
        }

        float pass = 1.0f;

        for (const auto& immunity : candidates) {
            if (!immunity->blockAll && !fromOther) {
                continue;
            }

            if (ignoreResistance && ActsAsResistance(*immunity)) {
                continue;
            }

            if (immunity->damageMask != 0 && !(immunity->damageMask & DamageTypeBit(type))) {
                continue;
            }

            if (!EffectMatches(*immunity, effect)) {
                continue;
            }

            if (immunity->source) {
                if (assumeFromOther || !source || !TriggerManager::ActorMatchesFilter(source, immunity->source)) {
                    continue;
                }
            }

            if (immunity->holder && !TriggerManager::ActorMatchesFilter(target, immunity->holder)) {
                continue;
            }

            // Below 0 it amplifies (-50 = +50%); the floor only guards against a typo or a wild Global.
            const float percent = std::clamp(ConfigUtils::GetNumericValue(immunity->percentBlocked), -1000.0f, 100.0f);

            pass *= 1.0f - percent / 100.0f;

            if (!assumeFromOther) {
                logger::debug("Immunity '{}' on {:08X} (av {}): {} {:.0f}% -> x{:.2f}", immunity->name,
                              target->GetFormID(), static_cast<int>(av), percent < 0.0f ? "amplifies by" : "blocks",
                              std::abs(percent), 1.0f - percent / 100.0f);
            }
        }

        return pass;
    }

    bool ResolveDamageTypes(const ImmunityConfig& config, ResolvedImmunity& out) {
        struct Entry {
            std::string_view name;
            ImmunityManager::DamageType type;
        };

        static constexpr Entry entries[] = {
            {"Physical", ImmunityManager::DamageType::Physical}, {"Fire", ImmunityManager::DamageType::Fire},
            {"Frost", ImmunityManager::DamageType::Frost},       {"Shock", ImmunityManager::DamageType::Shock},
            {"Poison", ImmunityManager::DamageType::Poison},     {"Magic", ImmunityManager::DamageType::Magic},
            {"Fall", ImmunityManager::DamageType::Fall},
        };

        for (const auto& name : config.damageTypes) {
            const auto it = std::find_if(std::begin(entries), std::end(entries),
                                         [&](const Entry& entry) { return ConfigUtils::KeyEquals(name, entry.name); });

            if (it == std::end(entries)) {
                ConfigLog::Get()->error(
                    "Immunity '{}': unknown DamageType '{}' (expected Physical/Fire/Frost/Shock/Poison/Magic/Fall)",
                    config.name, name);
                return false;
            }

            out.damageMask |= DamageTypeBit(it->type);
        }

        return true;
    }

    constexpr int kMaxIncludeDepth = 8;

    // Both run with stateMutex held.
    void AddReference(RE::FormID formID, const std::string& name, int depth) {
        auto immunity = FindResolved(name);

        if (!immunity) {
            return;
        }

        ++active[formID][immunity->name];

        if (depth >= kMaxIncludeDepth) {
            return;
        }

        for (const auto& included : immunity->includes) {
            AddReference(formID, included, depth + 1);
        }
    }

    void DropReference(RE::FormID formID, const std::string& name, int depth) {
        auto actorIt = active.find(formID);

        if (actorIt != active.end()) {
            for (auto it = actorIt->second.begin(); it != actorIt->second.end(); ++it) {
                if (!ConfigUtils::KeyEquals(it->first, name)) {
                    continue;
                }

                if (--it->second == 0) {
                    actorIt->second.erase(it);
                }

                break;
            }

            if (actorIt->second.empty()) {
                active.erase(actorIt);
            }
        }

        if (depth >= kMaxIncludeDepth) {
            return;
        }

        if (auto immunity = FindResolved(name)) {
            for (const auto& included : immunity->includes) {
                DropReference(formID, included, depth + 1);
            }
        }
    }

    bool ResolveAVs(const ImmunityConfig& config, ResolvedImmunity& out) {
        auto* avList = RE::ActorValueList::GetSingleton();

        for (auto token : config.avNames) {
            ConfigUtils::Trim(token);

            const auto colon = token.find(':');

            if (colon != std::string::npos) {
                std::string type = token.substr(0, colon);
                ConfigUtils::Trim(type);

                if (!ConfigUtils::KeyEquals(type, "ActorValue")) {
                    ConfigLog::Get()->error("Immunity '{}': unknown AV type '{}' (expected ActorValue:Name)",
                                            config.name, type);
                    return false;
                }

                token = token.substr(colon + 1);
                ConfigUtils::Trim(token);
            }

            if (ConfigUtils::KeyEquals(token, "All")) {
                out.allAVs = true;
                continue;
            }

            const auto av = avList ? avList->LookupActorValueByName(token.c_str()) : RE::ActorValue::kNone;

            if (av == RE::ActorValue::kNone) {
                ConfigLog::Get()->error("Immunity '{}': ActorValue '{}' in AV= was not found", config.name, token);
                return false;
            }

            out.avs.push_back(av);
        }

        return out.allAVs || !out.avs.empty();
    }
}

void ImmunityManager::Resolve() {
    std::vector<std::shared_ptr<ResolvedImmunity>> newResolved;

    for (auto& config : ConfigManager::GetMutableImmunities()) {
        if (config.invalid) {
            ConfigLog::Get()->error("Immunity '{}' skipped: it has errors in the .ini (see above)", config.name);
            continue;
        }

        if (!config.blockDecrease && !config.blockIncrease) {
            ConfigLog::Get()->error("Immunity '{}' skipped: BlockDecrease and BlockIncrease are both false",
                                    config.name);
            continue;
        }

        auto immunity = std::make_shared<ResolvedImmunity>();

        immunity->name = config.name;
        immunity->blockDecrease = config.blockDecrease;
        immunity->blockIncrease = config.blockIncrease;
        immunity->blockAll = config.blockAll;

        immunity->includes = config.includes;
        immunity->autoApply = config.autoApply;

        if (!ResolveDamageTypes(config, *immunity)) {
            ConfigLog::Get()->error("Immunity '{}' skipped: invalid DamageType=", config.name);
            continue;
        }

        // Without AV=, the immunity only groups the ones it Includes=.
        const bool onlyGroups = config.avNames.empty() && !config.includes.empty();

        if (!onlyGroups && !ResolveAVs(config, *immunity)) {
            ConfigLog::Get()->error("Immunity '{}' skipped: AV= is empty or invalid", config.name);
            continue;
        }

        ConfigUtils::ResolveNumericValue(config.percentBlocked);
        immunity->percentBlocked = config.percentBlocked;

        bool keywordsOk = true;

        auto resolveKeywords = [&](const std::vector<std::string>& names, std::vector<RE::BGSKeyword*>& out,
                                   const char* key) {
            for (const auto& name : names) {
                auto* keyword = RE::TESForm::LookupByEditorID<RE::BGSKeyword>(name);

                if (!keyword) {
                    ConfigLog::Get()->error("Immunity '{}': keyword '{}' in {}= was not found", config.name, name, key);
                    keywordsOk = false;
                    continue;
                }

                out.push_back(keyword);
            }
        };

        resolveKeywords(config.effectHasKeywords, immunity->effectHas, "EffectHasKeyword");
        resolveKeywords(config.effectHasNotKeywords, immunity->effectHasNot, "EffectHasNotKeyword");

        // A bad keyword must not silently widen the rule (a missing EffectHasKeyword= would match every effect).
        if (!keywordsOk) {
            ConfigLog::Get()->error("Immunity '{}' skipped: EffectHasKeyword=/EffectHasNotKeyword= failed to resolve",
                                    config.name);
            continue;
        }

        const bool hasHolderConditions = HasAnyCondition(config.holderConditions);
        const bool hasSourceConditions = HasAnyCondition(config.sourceConditions);

        if (hasHolderConditions) {
            immunity->holder = TriggerManager::BuildActorFilter(config.holderConditions, "Immunity " + config.name, "");

            if (!immunity->holder) {
                ConfigLog::Get()->error("Immunity '{}' skipped: HasForm=/HasNotForm=/... failed to resolve",
                                        config.name);
                continue;
            }
        }

        if (hasSourceConditions) {
            immunity->source =
                TriggerManager::BuildActorFilter(config.sourceConditions, "Immunity " + config.name, "Source");

            if (!immunity->source) {
                ConfigLog::Get()->error("Immunity '{}' skipped: SourceHasForm=/SourceHasNotForm=/... failed to resolve",
                                        config.name);
                continue;
            }
        }

        ConfigLog::Get()->info("Immunity '{}': {} AV(s){}, decrease={}, increase={}, blockAll={}, auto={}", config.name,
                               immunity->avs.size(), immunity->allAVs ? " + All" : "", immunity->blockDecrease,
                               immunity->blockIncrease, immunity->blockAll, immunity->autoApply);

        newResolved.push_back(std::move(immunity));
    }

    // Every Includes= entry must name a rule that resolved.
    std::vector<std::string> resolvedNames;

    for (const auto& immunity : newResolved) {
        resolvedNames.push_back(immunity->name);
    }

    std::erase_if(newResolved, [&](const ResolvedPtr& immunity) {
        for (const auto& included : immunity->includes) {
            const bool found = std::any_of(resolvedNames.begin(), resolvedNames.end(), [&](const std::string& name) {
                return ConfigUtils::KeyEquals(name, included);
            });

            if (!found) {
                ConfigLog::Get()->error("Immunity '{}' skipped: Includes= references unknown or skipped immunity '{}'",
                                        immunity->name, included);
                return true;
            }
        }

        return false;
    });

    // An Auto= immunity makes everything it Includes= automatic too (it's applied "as a whole").
    for (bool changed = true; changed;) {
        changed = false;

        for (const auto& immunity : newResolved) {
            if (!immunity->autoApply) {
                continue;
            }

            for (const auto& included : immunity->includes) {
                for (const auto& other : newResolved) {
                    if (!other->autoApply && ConfigUtils::KeyEquals(other->name, included)) {
                        other->autoApply = true;
                        changed = true;
                    }
                }
            }
        }
    }

    std::vector<ResolvedPtr> newAuto;

    for (const auto& immunity : newResolved) {
        if (immunity->autoApply) {
            newAuto.push_back(immunity);
        }
    }

    ConfigLog::Get()->info("Resolved {} immunity rule(s), {} automatic", newResolved.size(), newAuto.size());

    std::lock_guard lock(stateMutex);

    resolved.assign(newResolved.begin(), newResolved.end());
    autoRules = std::move(newAuto);
}

void ImmunityManager::Apply(RE::Actor* actor, const std::string& name) {
    if (!actor || name.empty()) {
        return;
    }

    std::lock_guard lock(stateMutex);

    if (!FindResolved(name)) {
        logger::warn("Immunity '{}' is unknown or was skipped (see the INI log)", name);
        return;
    }

    AddReference(actor->GetFormID(), name, 0);
}

void ImmunityManager::Remove(RE::Actor* actor, const std::string& name) {
    if (!actor || name.empty()) {
        return;
    }

    std::lock_guard lock(stateMutex);

    DropReference(actor->GetFormID(), name, 0);
}

void ImmunityManager::RemoveAll(RE::Actor* actor) {
    if (!actor) {
        return;
    }

    std::lock_guard lock(stateMutex);

    active.erase(actor->GetFormID());
}

float ImmunityManager::GetPassFraction(RE::Actor* target, RE::Actor* source, RE::ActorValue av, bool deltaIsNegative,
                                       DamageType type, const RE::EffectSetting* effect) {
    return Evaluate(target, source, false, av, deltaIsNegative, type, effect);
}

bool ImmunityManager::IsImmune(RE::Actor* target, RE::ActorValue av, bool deltaIsNegative, DamageType type,
                               RE::Actor* source, const RE::EffectSetting* effect) {
    return Evaluate(target, source, true, av, deltaIsNegative, type, effect) <= 0.0f;
}

ImmunityManager::DamageType ImmunityManager::DamageTypeOf(const RE::EffectSetting* effect) {
    if (!effect) {
        return DamageType::Unknown;
    }

    switch (effect->data.resistVariable) {
        case RE::ActorValue::kResistFire:
            return DamageType::Fire;
        case RE::ActorValue::kResistFrost:
            return DamageType::Frost;
        case RE::ActorValue::kResistShock:
            return DamageType::Shock;
        case RE::ActorValue::kPoisonResist:
            return DamageType::Poison;
        default:
            return DamageType::Magic;
    }
}

void ImmunityManager::ClearRuntimeState() {
    std::lock_guard lock(stateMutex);

    active.clear();
}

void ImmunityManager::Save(SKSE::SerializationInterface* serialization, std::uint32_t recordType,
                           std::uint32_t version) {
    std::lock_guard lock(stateMutex);

    if (!serialization->OpenRecord(recordType, version)) {
        return;
    }

    const std::uint32_t actorCount = static_cast<std::uint32_t>(active.size());

    SerializationUtils::Write(serialization, actorCount);

    for (const auto& [formID, entries] : active) {
        SerializationUtils::Write(serialization, formID);

        const std::uint32_t entryCount = static_cast<std::uint32_t>(entries.size());

        SerializationUtils::Write(serialization, entryCount);

        for (const auto& [name, count] : entries) {
            SerializationUtils::WriteString(serialization, name);
            SerializationUtils::Write(serialization, count);
        }
    }

    logger::info("Saved immunities for {} actor(s)", actorCount);
}

void ImmunityManager::Load(SKSE::SerializationInterface* serialization, std::uint32_t /*version*/) {
    std::lock_guard lock(stateMutex);

    std::uint32_t actorCount = 0;

    SerializationUtils::Read(serialization, actorCount);

    std::uint32_t restoredActors = 0;

    for (std::uint32_t a = 0; a < actorCount; a++) {
        RE::FormID savedFormID = 0;
        std::uint32_t entryCount = 0;

        SerializationUtils::Read(serialization, savedFormID);
        SerializationUtils::Read(serialization, entryCount);

        // Read the whole block first so the stream stays aligned even if the actor can't be resolved.
        std::vector<std::pair<std::string, std::uint32_t>> entries;
        entries.reserve(entryCount);

        for (std::uint32_t i = 0; i < entryCount; i++) {
            std::string name;
            std::uint32_t count = 0;

            SerializationUtils::ReadString(serialization, name);
            SerializationUtils::Read(serialization, count);

            entries.emplace_back(std::move(name), count);
        }

        RE::FormID resolvedFormID = 0;

        if (!serialization->ResolveFormID(savedFormID, resolvedFormID)) {
            logger::warn("Could not resolve saved actor FormID {:08X}, dropping its immunities", savedFormID);
            continue;
        }

        auto* actor = RE::TESForm::LookupByID<RE::Actor>(resolvedFormID);

        if (!actor) {
            logger::warn("Saved actor {:08X} no longer exists, dropping its immunities", resolvedFormID);
            continue;
        }

        auto& map = active[resolvedFormID];

        for (const auto& [name, count] : entries) {
            if (count > 0) {
                map[name] += count;
            }
        }

        restoredActors++;
    }

    logger::info("Loaded immunities for {} actor(s)", restoredActors);
}