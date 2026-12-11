#include "AWAAbilityManager.h"

#include <algorithm>
#include <cmath>
#include <mutex>
#include <unordered_map>
#include <unordered_set>

#include "AWAAlchemyManager.h"
#include "AWACombatManager.h"
#include "AWAConfigLog.h"
#include "AWAConfigUtils.h"
#include "AWAEquipUtils.h"
#include "AWAFormUtils.h"
#include "AWAMagicManager.h"
#include "AWANotificationManager.h"
#include "RE/M/MagicItem.h"
#include "RE/M/MagicSystem.h"
#include "RE/P/PlayerCharacter.h"
#include "RE/T/TESDataHandler.h"
#include "RE/T/TESGlobal.h"
#include "SKSE/SKSE.h"

namespace logger = SKSE::log;

namespace {

    // Returns true (blocked) after showing the right notification. Only for Activate/Equip/Consume
    // (always the player); Triggers cast directly, without going through here.
    bool IsBlockedBySwimOrMount(const AbilityInputConfig& ability) {
        auto* player = RE::PlayerCharacter::GetSingleton();

        if (!player) {
            return false;
        }

        if (!ability.allowWhenSwimming) {
            auto* actorState = player->AsActorState();

            if (actorState && actorState->IsSwimming()) {
                logger::info("'{}' blocked: player is swimming", ability.name);

                AWANotification::NotificationManager::Show(AWANotification::Type::CannotUseWhileSwimming);

                return true;
            }
        }

        if (!ability.allowWhenRidingMount) {
            if (player->IsOnMount()) {
                logger::info("'{}' blocked: player is riding a mount", ability.name);

                AWANotification::NotificationManager::Show(AWANotification::Type::CannotUseWhileRidingMount);

                return true;
            }
        }

        return false;
    }

    // The 5 raw form types a direct Rank=/Entries= reference can use (mirrors AbilityType minus
    // Unknown), checked at synthesis time so a typo like "Spel:MyEditorID" gets a clear message.
    bool IsValidDirectReferenceType(const std::string& type) {
        return type == "Spell" || type == "Shout" || type == "Weapon" || type == "Potion" || type == "Poison";
    }

    // Rank=/Entries= entries can reference a raw form directly ("Poison:MyPoison") instead of an
    // existing [Name] section ("Ability:MyPoison"). Synthesizes one anonymous AbilityInputConfig per
    // unique direct reference (only EditorID= set) into 'abilities', so the main resolution loop in
    // InstallAbilities() treats it like any declared ability. 'seen' is shared across calls, so the
    // same reference used in a Rank= and a Cycle's Entries= creates only one synthetic ability.
    // 'context' is only for the warning (ex: "Cycle 'MyCycle'").
    void SynthesizeReferencesFrom(std::vector<AbilityReference>& refs, std::vector<AbilityInputConfig>& abilities,
                                  std::unordered_set<std::string>& seen, const std::string& context) {
        for (auto& ref : refs) {
            if (ref.type == "Ability") {
                continue;
            }

            if (!IsValidDirectReferenceType(ref.type)) {
                ConfigLog::Get()->warn(
                    "{}: entry '{}:{}' doesn't use a known type (Ability/Spell/Shout/Weapon/Potion/Poison), "
                    "ignoring it",
                    context, ref.type, ref.editorID);

                continue;
            }

            std::string syntheticName = FormUtils::ResolveReferenceName(ref);

            if (!seen.insert(syntheticName).second) {
                continue;
            }

            AbilityInputConfig synthetic;
            synthetic.name = syntheticName;
            synthetic.editorID = ref.editorID;

            abilities.push_back(std::move(synthetic));
        }
    }

    // Runs SynthesizeReferencesFrom over every field that can carry a direct reference (an Ability's
    // Rank=, plus Cycle/Skill/Trigger Entries=). Must run BEFORE the main resolution loop (appending
    // while range-for iterating would invalidate iterators) and before any manager resolves these
    // fields (CycleManager::RegisterCycle, SkillManager::LoadSkills, TriggerManager::InstallTriggers,
    // ResolveRankChains): InstallAbilities() already runs before all of them.
    void SynthesizeDirectReferences(std::vector<AbilityInputConfig>& abilities) {
        std::unordered_set<std::string> seen;

        // Snapshot the count: 'abilities' grows as we append, and only pre-existing ones can have a
        // Rank= to scan.
        std::size_t originalCount = abilities.size();

        for (std::size_t i = 0; i < originalCount; ++i) {
            SynthesizeReferencesFrom(abilities[i].rankNames, abilities, seen,
                                     fmt::format("Ability '{}'", abilities[i].name));
        }

        for (auto& cycle : ConfigManager::GetMutableCycles()) {
            SynthesizeReferencesFrom(cycle.entries, abilities, seen, fmt::format("Cycle '{}'", cycle.name));
        }

        for (auto& skill : ConfigManager::GetMutableSkills()) {
            SynthesizeReferencesFrom(skill.entries, abilities, seen, fmt::format("Skill '{}'", skill.name));
        }

        for (auto& trigger : ConfigManager::GetMutableTriggers()) {
            SynthesizeReferencesFrom(trigger.entryNames, abilities, seen, fmt::format("Trigger '{}'", trigger.name));
        }
    }

    void ResolveRankChains(std::vector<AbilityInputConfig>& abilities) {
        for (auto& ability : abilities) {
            if (ability.rankNames.empty()) {
                continue;
            }

            ability.rankChain.clear();
            ability.rankChain.push_back(&ability);

            std::unordered_set<std::string> visited;
            visited.insert(ability.name);

            const AbilityInputConfig* current = &ability;
            bool cycleDetected = false;

            while (current && !current->rankNames.empty()) {
                const AbilityInputConfig* lastAdded = nullptr;

                for (const auto& ref : current->rankNames) {
                    std::string targetName = FormUtils::ResolveReferenceName(ref);

                    if (visited.contains(targetName)) {
                        ConfigLog::Get()->error("Ability '{}': cycle detected in the rank chain at '{}', stopping here.",
                                                ability.name, targetName);

                        cycleDetected = true;
                        break;
                    }

                    auto it =
                        std::find_if(abilities.begin(), abilities.end(),
                                     [&](const AbilityInputConfig& candidate) { return candidate.name == targetName; });

                    if (it == abilities.end()) {
                        ConfigLog::Get()->warn("Ability '{}' references unknown rank '{}:{}'", ability.name, ref.type,
                                               ref.editorID);

                        continue;
                    }

                    ability.rankChain.push_back(&(*it));

                    visited.insert(targetName);

                    lastAdded = &(*it);
                }

                if (cycleDetected || !lastAdded) {
                    // cycle, or no new name resolved at this level: stop following the chain
                    break;
                }

                // keep following from the last rank resolved at this level (the strongest so far)
                current = lastAdded;
            }

            ConfigLog::Get()->info("Ability '{}' rank chain resolved with {} rank(s)", ability.name,
                                   ability.rankChain.size());
        }
    }

    // Rank inheritance. A rank written as a direct reference (Rank=Poison:X, Spell:X...) is
    // synthesized as a bare ability (only the form, everything else default), so it would otherwise
    // fall back to defaults for the fields below instead of behaving like the ability that listed it.
    //  - Direct-reference rank (name starts with "__Direct_"): inherits ALL of them from the ability
    //    that listed it.
    //  - Rank declared as its own section (Rank=Ability:Name): keeps what that section wrote
    //    explicitly and inherits only the fields it left unset (AbilityInputConfig::...Set).
    // Inherited: RequiresOwnership=, ApplyOn=, ApplyDose=, Slot=, AutoApply=, AutoApplyMode=,
    // AutoApplyOnKeyword=. If two abilities list the same direct reference, the last processed wins.
    // Runs AFTER the main loop of InstallAbilities(), so what is copied is already resolved
    // (Global-backed AutoApply/AutoApplyMode as live values, keywords looked up).
    void InheritRankSettings(std::vector<AbilityInputConfig>& abilities) {
        for (const auto& head : abilities) {
            if (head.rankChain.size() < 2) {
                continue;
            }

            for (std::size_t i = 1; i < head.rankChain.size(); ++i) {
                const std::string& rankName = head.rankChain[i]->name;

                auto it = std::find_if(abilities.begin(), abilities.end(),
                                       [&](const AbilityInputConfig& candidate) { return candidate.name == rankName; });

                if (it == abilities.end()) {
                    continue;
                }

                auto& rank = *it;

                const bool direct = rankName.rfind("__Direct_", 0) == 0;

                auto inherits = [&](bool setOnRank) { return direct || !setOnRank; };

                if (inherits(rank.requiresOwnershipSet)) {
                    rank.requiresOwnership = head.requiresOwnership;
                }

                if (inherits(rank.applyOnSet)) {
                    rank.applyOn = head.applyOn;
                }

                if (inherits(rank.applyDoseSet)) {
                    rank.applyDose = head.applyDose;
                }

                if (inherits(rank.slotSet)) {
                    rank.slot = head.slot;
                }

                if (inherits(rank.autoApplySet)) {
                    rank.autoApply = head.autoApply;
                    rank.autoApplyUsesGlobalForm = head.autoApplyUsesGlobalForm;
                    rank.autoApplyGlobalCode = head.autoApplyGlobalCode;
                }

                if (inherits(rank.autoApplyModeSet)) {
                    rank.autoApplyMode = head.autoApplyMode;
                    rank.autoApplyModeUsesGlobalForm = head.autoApplyModeUsesGlobalForm;
                    rank.autoApplyModeGlobalCode = head.autoApplyModeGlobalCode;
                }

                if (inherits(rank.autoApplyOnKeywordSet)) {
                    rank.autoApplyOnKeywords = head.autoApplyOnKeywords;
                    rank.resolvedAutoApplyKeywords = head.resolvedAutoApplyKeywords;
                }
            }
        }
    }

    // Resolves and applies DefaultMagnitude=/DefaultDuration= onto the ability's resolved form,
    // position i -> effect i (same index as SetNthEffectMagnitude/Duration). Logged no-op if the form
    // isn't an RE::MagicItem (Spell/Potion/Poison only). Must finish before SkillManager::LoadSkills(),
    // which snapshots whatever is on the effect as the base for UpdateOnLevelUp= per-level additions.
    void ApplyDefaultEffectValues(AbilityInputConfig& ability, RE::TESForm* form) {
        if (ability.defaultMagnitude.empty() && ability.defaultDuration.empty()) {
            return;
        }

        auto* magicItem = form ? form->As<RE::MagicItem>() : nullptr;

        if (!magicItem) {
            ConfigLog::Get()->warn(
                "'{}': DefaultMagnitude=/DefaultDuration= is set, but the resolved form isn't a Spell/Potion/"
                "Poison -- ignoring",
                ability.name);

            return;
        }

        auto& effects = magicItem->effects;

        for (std::size_t i = 0; i < ability.defaultMagnitude.size(); i++) {
            if (!ability.defaultMagnitude[i]) {
                continue;
            }

            if (i >= effects.size()) {
                ConfigLog::Get()->warn("'{}': DefaultMagnitude position {} is out of range ({} effect(s) on this form)",
                             ability.name, i, effects.size());

                continue;
            }

            ConfigUtils::ResolveNumericValue(*ability.defaultMagnitude[i]);

            effects[i]->effectItem.magnitude = ConfigUtils::GetNumericValue(*ability.defaultMagnitude[i]);
        }

        for (std::size_t i = 0; i < ability.defaultDuration.size(); i++) {
            if (!ability.defaultDuration[i]) {
                continue;
            }

            if (i >= effects.size()) {
                ConfigLog::Get()->warn("'{}': DefaultDuration position {} is out of range ({} effect(s) on this form)",
                             ability.name, i, effects.size());

                continue;
            }

            ConfigUtils::ResolveNumericValue(*ability.defaultDuration[i]);

            effects[i]->effectItem.duration =
                static_cast<std::int32_t>(ConfigUtils::GetNumericValue(*ability.defaultDuration[i]));
        }
    }

    // FormID -> TrackUse= Global. Rebuilt by InstallAbilities() (kDataLoaded and ReloadConfig, which may
    // run off the game thread) and read by the cast/drink/hit listeners, so every access is locked.
    std::unordered_map<RE::FormID, RE::TESGlobal*> trackUseTargets;
    std::mutex trackUseMutex;
}

void AbilityManager::IncrementTrackUse(RE::FormID formID) {
    std::lock_guard lock(trackUseMutex);

    if (auto it = trackUseTargets.find(formID); it != trackUseTargets.end()) {
        it->second->value += 1.0f;
    }
}

namespace {
    // Resolves a Global-backed enum field (AutoApply=/AutoApplyMode=) to its integer code in
    // [0,maxCode], same rules as CostAV=Global:...: resolves the Global, falls back to the .ini word's
    // code if it can't be found, and an out-of-range LIVE Global value is logged and the Global itself
    // reset to 0.
    int ResolveGlobalCode(NumericValue& value, int maxCode, const std::string& abilityName, const char* key) {
        ConfigUtils::ResolveNumericValue(value);

        if (!value.globalEditorID.empty() && !value.resolvedGlobal) {
            ConfigLog::Get()->error("'{}': {} Global '{}' could not be resolved", abilityName, key,
                                    value.globalEditorID);
        }

        float code = ConfigUtils::GetNumericValue(value);

        if (value.resolvedGlobal) {
            int rounded = static_cast<int>(std::lround(code));

            if (rounded < 0 || rounded > maxCode) {
                ConfigLog::Get()->warn("'{}': {} Global '{}' has an out-of-range value ({}), resetting it to 0",
                                       abilityName, key, value.globalEditorID, rounded);

                value.resolvedGlobal->value = 0.0f;
                code = 0.0f;
            }
        }

        return static_cast<int>(std::lround(code));
    }
}

void AbilityManager::InstallAbilities() {
    std::unordered_map<RE::FormID, RE::TESGlobal*> newTrackUseTargets;

    std::size_t detected = 0;
    std::size_t unknown = 0;

    auto& abilities = ConfigManager::GetMutableAbilityInputs();

    SynthesizeDirectReferences(abilities);

    for (auto& ability : abilities) {
        auto* form = FormUtils::ResolveForm(ability);

        ability.type = FormUtils::DetectAbilityType(form);

        if (ability.type == AbilityType::Unknown) {
            ConfigLog::Get()->error(
                "'{}': could not auto-detect a supported type (form is not Spell/Weapon/Potion/Poison/Shout)",
                ability.name);

            unknown++;
            continue;
        }

        detected++;

        // DisplayName= is an optional override: default to the form's native Name (see
        // FormUtils::GetNativeName), falling back to the section name if the form has none.
        if (ability.displayName.empty()) {
            ability.displayName = FormUtils::GetNativeName(form);

            if (ability.displayName.empty()) {
                ability.displayName = ability.name;
            }
        }

        if (!ability.editorID.empty()) {
            std::string resolvedPlugin;

            if (auto* file = form->GetFile(0)) {
                resolvedPlugin = file->GetFilename();
            }

            ConfigLog::Get()->info("'{}': EditorID '{}' resolved to {:08X} ({})", ability.name, ability.editorID,
                                   form->GetFormID(), resolvedPlugin.empty() ? "unknown plugin" : resolvedPlugin);
        }

        if (ability.costAVUsesGlobalForm) {
            ConfigUtils::ResolveNumericValue(ability.costAVGlobalCode);

            if (!ability.costAVGlobalCode.globalEditorID.empty() && !ability.costAVGlobalCode.resolvedGlobal) {
                ConfigLog::Get()->error("'{}': CostAV Global '{}' could not be resolved", ability.name,
                                        ability.costAVGlobalCode.globalEditorID);
            }

            float code = ConfigUtils::GetNumericValue(ability.costAVGlobalCode);

            // Only a live (resolved) Global can hold a bad value: the fallback code baked in at parse time
            // always comes from the fixed Magicka/Stamina/Health table.
            if (ability.costAVGlobalCode.resolvedGlobal) {
                int rounded = static_cast<int>(std::lround(code));

                if (rounded < 0 || rounded > 2) {
                    ConfigLog::Get()->warn(
                        "'{}': CostAV Global '{}' has an out-of-range value ({}), resetting it to 0 (Magicka)",
                        ability.name, ability.costAVGlobalCode.globalEditorID, rounded);

                    ability.costAVGlobalCode.resolvedGlobal->value = 0.0f;
                    code = 0.0f;
                }
            }

            ability.resolvedCostAV = ConfigUtils::CostAVCodeToActorValue(code);
        } else if (!ability.costAV.empty()) {
            auto av = RE::ActorValueList::GetSingleton()->LookupActorValueByName(ability.costAV.c_str());

            if (av == RE::ActorValue::kNone) {
                ConfigLog::Get()->warn("'{}': CostAV '{}' is not a known Actor Value, ignoring", ability.name,
                                       ability.costAV);
            } else if (av != RE::ActorValue::kMagicka) {
                ability.resolvedCostAV = av;
            }
        }

        if (ability.autoApplyUsesGlobalForm) {
            ability.autoApply = ResolveGlobalCode(ability.autoApplyGlobalCode, 1, ability.name, "AutoApply") == 1;
        }

        if (ability.autoApplyModeUsesGlobalForm) {
            ability.autoApplyMode = ConfigUtils::AutoApplyModeFromCode(
                ResolveGlobalCode(ability.autoApplyModeGlobalCode, 2, ability.name, "AutoApplyMode"));
        }

        if (!ability.trackUseGlobal.empty()) {
            if (auto* global = FormUtils::LookupRef<RE::TESGlobal>(ability.trackUseGlobal)) {
                if (auto* form = FormUtils::ResolveForm(ability)) {
                    newTrackUseTargets[form->GetFormID()] = global;
                }
            } else {
                ConfigLog::Get()->warn("'{}': TrackUse Global '{}' could not be resolved", ability.name,
                                       ability.trackUseGlobal);
            }
        }

        ApplyDefaultEffectValues(ability, form);

        if (ability.type == AbilityType::Poison) {
            // ApplyDose is a NumericValue (literal or "Global:Name"): resolved like every other
            // NumericValue field; AlchemyManager::ApplyPoison reads it back with GetNumericValue.
            ConfigUtils::ResolveNumericValue(ability.applyDose);

            if (!ability.applyDose.globalEditorID.empty() && !ability.applyDose.resolvedGlobal) {
                ConfigLog::Get()->error("'{}': ApplyDose Global '{}' could not be resolved", ability.name,
                                        ability.applyDose.globalEditorID);
            }

            ability.resolvedAutoApplyKeywords.clear();

            for (const auto& keywordName : ability.autoApplyOnKeywords) {
                auto* keyword = FormUtils::LookupRef<RE::BGSKeyword>(keywordName);

                if (!keyword) {
                    ConfigLog::Get()->error("'{}': AutoApplyOnKeyword '{}' could not be resolved", ability.name,
                                            keywordName);
                    continue;
                }

                ability.resolvedAutoApplyKeywords.push_back(keyword);
            }
        }

        // Per-type AllowWhenSwimming/AllowWhenRidingMount defaults, only when the .ini didn't set them.
        // Weapon/Shout: both true (normal in vanilla). Potion/Spell/Poison: only AllowWhenRidingMount
        // true (swimming stays blocked: drinking/casting mid-swim isn't a vanilla animation state).
        // Unknown is left alone (both false).
        switch (ability.type) {
            case AbilityType::Weapon:
            case AbilityType::Shout:
                if (!ability.allowWhenSwimmingSet) {
                    ability.allowWhenSwimming = true;
                }

                if (!ability.allowWhenRidingMountSet) {
                    ability.allowWhenRidingMount = true;
                }

                break;

            case AbilityType::Potion:
            case AbilityType::Poison:
            case AbilityType::Spell:
                if (!ability.allowWhenRidingMountSet) {
                    ability.allowWhenRidingMount = true;
                }

                break;

            default:
                break;
        }
    }

    ResolveRankChains(abilities);
    InheritRankSettings(abilities);

    {
        std::lock_guard lock(trackUseMutex);
        trackUseTargets = std::move(newTrackUseTargets);
    }

    ConfigLog::Get()->info("Auto-detected type for {} ability(ies) ({} unknown)", detected, unknown);
}

void AbilityManager::Install() {
    static bool installed = false;

    if (installed) {
        return;
    }

    installed = true;

    MagicManager::RegisterSpellCastListener([](const MagicManager::SpellCastEvent& event) {
        if (event.isPlayer && event.spell) {
            IncrementTrackUse(event.spell->GetFormID());
        }
    });

    AlchemyManager::RegisterListener([](const AlchemyManager::DrinkPotionEvent& event) {
        if (event.actor == RE::PlayerCharacter::GetSingleton() && event.potion) {
            IncrementTrackUse(event.potion->GetFormID());
        }
    });

    CombatManager::RegisterListener([](const CombatManager::CombatHitEvent& event) {
        if (event.isPlayerAttacker && event.weapon) {
            IncrementTrackUse(event.weapon->GetFormID());
        }
    });

    logger::info("AbilityManager TrackUse listeners installed");
}

bool AbilityManager::PlayerKnowsAbility(const AbilityInputConfig& ability) {
    auto* form = FormUtils::ResolveForm(ability);

    if (!form) {
        return false;
    }

    auto* player = RE::PlayerCharacter::GetSingleton();

    if (!player) {
        return false;
    }

    switch (ability.type) {
        case AbilityType::Spell: {
            auto* spell = form->As<RE::SpellItem>();

            return spell && player->HasSpell(spell);
        }

        case AbilityType::Shout: {
            auto* shout = form->As<RE::TESShout>();

            return shout && shout->GetKnown();
        }

        case AbilityType::Weapon:
        case AbilityType::Potion:
        case AbilityType::Poison: {
            auto* object = form->As<RE::TESBoundObject>();

            return object && player->GetItemCount(object) > 0;
        }

        default:
            return true;
    }
}

const AbilityInputConfig& AbilityManager::ResolveRank(const AbilityInputConfig& ability, bool requiresOwnership) {
    if (ability.rankChain.empty()) {
        return ability;
    }

    // No need to own it: always the strongest
    if (!requiresOwnership) {
        return *ability.rankChain.back();
    }

    // Must own it: the strongest rank the player already knows, searching strongest to weakest
    for (auto it = ability.rankChain.rbegin(); it != ability.rankChain.rend(); ++it) {
        if (PlayerKnowsAbility(**it)) {
            return **it;
        }
    }

    // No known rank: fall back to the base ability (rank 0) to keep the usual "not known" message
    return ability;
}

void AbilityManager::Activate(const AbilityInputConfig& ability) {
    logger::info("Activating '{}' ({:08X}) from {}", ability.name, ability.formID, ability.pluginName);

    if (IsBlockedBySwimOrMount(ability)) {
        return;
    }

    const auto& resolved = ResolveRank(ability, ability.requiresOwnership);

    auto* form = FormUtils::ResolveForm(resolved);
    if (!form) {
        return;
    }

    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player) {
        logger::error("Player not found");
        return;
    }

    switch (resolved.type) {
        case AbilityType::Spell: {
            auto* spell = form->As<RE::SpellItem>();

            if (!spell) {
                logger::error("'{}' is configured as Spell but the form is not a SpellItem.", resolved.name);
                return;
            }

            EnsureAvailable(resolved, ability.requiresOwnership);

            if (ability.requiresOwnership && !player->HasSpell(spell)) {
                logger::info("Player does not know '{}'", resolved.name);
                AWANotification::NotificationManager::Show(AWANotification::Type::SpellNotKnown);
                return;
            }

            player->GetMagicCaster(RE::MagicSystem::CastingSource::kInstant)
                ->CastSpellImmediate(spell, false, player, 1.0f, false, 0.0f, player);

            logger::info("Cast '{}' successfully", resolved.name);
            break;
        }

        case AbilityType::Weapon: {
            Equip(resolved, resolved.slot, ability.requiresOwnership);
            break;
        }

        case AbilityType::Potion: {
            Consume(resolved, ability.requiresOwnership);
            break;
        }

        case AbilityType::Poison: {
            AlchemyManager::ApplyPoison(resolved, ability.requiresOwnership);
            break;
        }

        case AbilityType::Shout: {
            // For now just equips; performing the shout itself will come later.
            Equip(resolved, EquipSlot::Voice, ability.requiresOwnership);
            break;
        }

        default: {
            logger::error("Activate is not supported for '{}'", resolved.name);
            break;
        }
    }
}

void AbilityManager::EnsureAvailable(const AbilityInputConfig& ability, bool requiresOwnership) {
    if (requiresOwnership) {
        return;
    }

    auto* form = FormUtils::ResolveForm(ability);
    if (!form) {
        return;
    }

    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player) {
        return;
    }

    if (auto* shout = form->As<RE::TESShout>()) {
        if (!shout->GetKnown()) {
            player->AddShout(shout);

            logger::info("Added shout '{}'", ability.name);
        }

        return;
    }

    if (auto* spell = form->As<RE::SpellItem>()) {
        if (!player->HasSpell(spell)) {
            player->AddSpell(spell);

            logger::info("Added spell '{}'", ability.name);
        }

        return;
    }

    if (auto* weapon = form->As<RE::TESObjectWEAP>()) {
        if (player->GetItemCount(weapon) <= 0) {
            player->AddObjectToContainer(weapon, nullptr, 1, nullptr);

            logger::info("Added '{}' to player", ability.name);
        }

        return;
    }

    if (auto* potion = form->As<RE::AlchemyItem>()) {
        if (player->GetItemCount(potion) <= 0) {
            player->AddObjectToContainer(potion, nullptr, 1, nullptr);

            logger::info("Added '{}' to player", ability.name);
        }

        return;
    }
}

void AbilityManager::Equip(const AbilityInputConfig& ability, EquipSlot hand, bool requiresOwnership) {
    if (IsBlockedBySwimOrMount(ability)) {
        return;
    }

    const auto& resolved = ResolveRank(ability, requiresOwnership);

    auto* form = FormUtils::ResolveForm(resolved);
    if (!form) {
        return;
    }

    auto* spell = form->As<RE::SpellItem>();
    auto* weapon = form->As<RE::TESObjectWEAP>();
    auto* shout = form->As<RE::TESShout>();

    auto player = RE::PlayerCharacter::GetSingleton();
    if (!player) {
        return;
    }

    EnsureAvailable(resolved, requiresOwnership);

    switch (resolved.type) {
        case AbilityType::Spell: {
            if (!spell) {
                logger::error("'{}' is configured as Spell but the form is not a SpellItem.", resolved.name);
                return;
            }

            if (requiresOwnership && !player->HasSpell(spell)) {
                logger::info("Player does not know '{}'", resolved.name);
                AWANotification::NotificationManager::Show(AWANotification::Type::SpellNotKnown);
                return;
            }

            break;
        }

        case AbilityType::Shout: {
            if (!shout) {
                logger::error("'{}' is configured as Shout but the form is not a TESShout.", resolved.name);
                return;
            }

            if (requiresOwnership && !shout->GetKnown()) {
                logger::info("Player does not know shout '{}'", resolved.name);
                AWANotification::NotificationManager::Show(AWANotification::Type::ShoutNotKnown);
                return;
            }

            break;
        }

        case AbilityType::Weapon: {
            if (!weapon) {
                logger::error("'{}' is configured as Weapon but the form is not a Weapon.", resolved.name);
                return;
            }

            if (requiresOwnership && player->GetItemCount(weapon) <= 0) {
                logger::info("Player does not have '{}'", resolved.name);
                AWANotification::NotificationManager::Show(AWANotification::Type::WeaponNotOwned);
                return;
            }

            break;
        }

        default: {
            logger::error("Unsupported equip type '{}'", resolved.name);
            return;
        }
    }

    auto* slot = EquipUtils::GetEquipSlot(hand);

    if (!slot) {
        logger::error("Failed to obtain equip slot.");
        return;
    }

    auto* equipManager = RE::ActorEquipManager::GetSingleton();
    if (!equipManager) {
        return;
    }

    switch (resolved.type) {
        case AbilityType::Spell: {
            equipManager->EquipSpell(player, spell, slot);

            logger::info("Equipped spell '{}'", resolved.name);
            break;
        }

        case AbilityType::Shout: {
            equipManager->EquipShout(player, shout);

            logger::info("Equipped shout '{}'", resolved.name);
            break;
        }

        case AbilityType::Weapon: {
            equipManager->EquipObject(player, weapon, nullptr, 1, slot, true, true);

            logger::info("Equipped weapon '{}'", resolved.name);
            break;
        }

        default:
            break;
    }
}

void AbilityManager::Consume(const AbilityInputConfig& ability, bool requiresOwnership) {
    if (IsBlockedBySwimOrMount(ability)) {
        return;
    }

    const auto& resolved = ResolveRank(ability, requiresOwnership);

    auto* form = FormUtils::ResolveForm(resolved);
    if (!form) {
        return;
    }

    auto* potion = form->As<RE::AlchemyItem>();
    if (!potion) {
        logger::error("'{}' is not an AlchemyItem", resolved.name);
        return;
    }

    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player) {
        return;
    }

    EnsureAvailable(resolved, requiresOwnership);

    if (requiresOwnership && player->GetItemCount(potion) <= 0) {
        logger::info("Player does not have '{}'", resolved.name);
        AWANotification::NotificationManager::Show(AWANotification::Type::PotionNotOwned);
        return;
    }

    player->DrinkPotion(potion, nullptr);

    logger::info("Consumed '{}'", resolved.name);
}

bool AbilityManager::TryConsumeSilently(const AbilityInputConfig& ability, RE::Actor* actor) {
    auto* player = RE::PlayerCharacter::GetSingleton();

    if (!player || actor != player) {
        return false;
    }

    auto* form = FormUtils::ResolveForm(ability);
    if (!form) {
        return false;
    }

    auto* potion = form->As<RE::AlchemyItem>();
    if (!potion) {
        logger::error("'{}' is not an AlchemyItem", ability.name);
        return false;
    }

    if (player->GetItemCount(potion) <= 0) {
        return false;
    }

    player->DrinkPotion(potion, nullptr);

    logger::info("Consumed '{}' (silent)", ability.name);

    return true;
}