#include "AWASpellUtils.h"

#include "AWAConfigLog.h"
#include "AWAConfigManager.h"
#include "AWAFormUtils.h"
#include "SKSE/SKSE.h"

namespace logger = SKSE::log;

bool SpellUtils::ResolveEffect(const std::string& rawName, const std::string& ownerLabel, ResolvedEffect& out) {
    auto colon = rawName.find(':');

    if (colon == std::string::npos) {
        ConfigLog::Get()->error("{}: effect '{}' is missing a Type: prefix (Ability:/Keyword:/Perk:/Spell:)",
                                ownerLabel, rawName);
        return false;
    }

    std::string prefix = rawName.substr(0, colon);
    std::string id = rawName.substr(colon + 1);

    if (prefix == "Ability") {
        auto* ability = ConfigManager::GetAbilityInput(id);

        if (!ability) {
            ConfigLog::Get()->error("{}: effect references unknown ability '{}'", ownerLabel, id);
            return false;
        }

        auto* form = FormUtils::ResolveForm(*ability);
        auto* spell = form ? form->As<RE::SpellItem>() : nullptr;

        if (!spell) {
            ConfigLog::Get()->error(
                "{}: effect ability '{}' must be a Spell -- effects can only add/remove spells, keywords, or perks",
                ownerLabel, id);
            return false;
        }

        out.kind = EffectKind::Spell;
        out.form = spell;
        out.label = rawName;
        return true;
    }

    if (prefix == "Keyword") {
        auto* keyword = FormUtils::LookupRef<RE::BGSKeyword>(id);

        if (!keyword) {
            ConfigLog::Get()->error("{}: could not resolve Keyword '{}'", ownerLabel, id);
            return false;
        }

        out.kind = EffectKind::Keyword;
        out.form = keyword;
        out.label = rawName;
        return true;
    }

    if (prefix == "Perk") {
        auto* perk = FormUtils::LookupRef<RE::BGSPerk>(id);

        if (!perk) {
            ConfigLog::Get()->error("{}: could not resolve Perk '{}'", ownerLabel, id);
            return false;
        }

        out.kind = EffectKind::Perk;
        out.form = perk;
        out.label = rawName;
        return true;
    }

    if (prefix == "Spell") {
        auto* spell = FormUtils::LookupRef<RE::SpellItem>(id);

        if (!spell) {
            ConfigLog::Get()->error("{}: could not resolve Spell '{}'", ownerLabel, id);
            return false;
        }

        out.kind = EffectKind::Spell;
        out.form = spell;
        out.label = rawName;
        return true;
    }

    ConfigLog::Get()->error("{}: unknown effect type prefix '{}' in '{}'", ownerLabel, prefix, rawName);
    return false;
}

void SpellUtils::ApplyOrRemoveEffect(RE::Actor* actor, const ResolvedEffect& effect, bool apply) {
    if (!actor || !effect.form) {
        return;
    }

    switch (effect.kind) {
        case EffectKind::Spell: {
            auto* spell = effect.form->As<RE::SpellItem>();

            if (!spell) {
                return;
            }

            if (apply) {
                actor->AddSpell(spell);
            } else {
                actor->RemoveSpell(spell);
            }

            break;
        }

        case EffectKind::Perk: {
            auto* perk = effect.form->As<RE::BGSPerk>();

            if (!perk) {
                return;
            }

            // Actor::AddPerk/RemovePerk works per-reference, but only reliably takes effect on the player (a known
            // engine limitation on NPC references). For the player we keep the live enter/exit behavior.
            if (actor->IsPlayerRef()) {
                if (apply) {
                    actor->AddPerk(perk);
                } else {
                    actor->RemovePerk(perk);
                }

                break;
            }

            // NPCs: write the Perk to the shared ActorBase instead (same as SPID does), since that's the only thing
            // that works on NPCs. Because it's shared by every actor using that base, we only ever ADD it (once) and
            // never remove it on exit: the CK-side Perk is expected to gate its real effect behind a HasSpell Entry
            // Point Condition checking a marker Spell, which the Spell case above adds/removes per instance, live.
            // That keeps the effect applying only to the actor that's actually affected, even though the Perk itself
            // is present on every actor sharing that base.
            if (!apply) {
                break;
            }

            auto* base = actor->GetActorBase();

            if (!base) {
                return;
            }

            if (!base->GetPerkIndex(perk).has_value()) {
                base->AddPerk(perk, 1);
            }

            break;
        }

        case EffectKind::Keyword: {
            auto* keyword = effect.form->As<RE::BGSKeyword>();

            if (!keyword) {
                return;
            }

            // Unlike Spell/Perk (which apply to just this actor reference), Keywords only exist at the FORM level
            // here (BGSKeywordForm lives on the NPC base record). Applying one to a non-unique base would bleed onto
            // every other actor sharing that base (ex: every generic bandit using the same "BanditMelee" NPC): it's
            // only safe for unique actors (the player, named NPCs), so anything else is skipped with a warning.
            auto* base = actor->GetActorBase();

            if (!base || !base->IsUnique()) {
                logger::warn(
                    "Effect '{}': skipping Keyword application on actor {:08X} -- its base form isn't unique, "
                    "applying a keyword to it would affect every other actor sharing that base",
                    effect.label, actor->GetFormID());
                return;
            }

            auto* keywordForm = base->As<RE::BGSKeywordForm>();

            if (!keywordForm) {
                return;
            }

            if (apply) {
                keywordForm->AddKeyword(keyword);
            } else {
                keywordForm->RemoveKeyword(keyword);
            }

            break;
        }
    }
}

bool SpellUtils::CastSpell(RE::SpellItem* spell, RE::Actor* caster, RE::Actor* target, float magnitudeOverride) {
    if (!spell || !caster || !target) {
        return false;
    }

    auto* magicCaster = caster->GetMagicCaster(RE::MagicSystem::CastingSource::kInstant);

    if (!magicCaster) {
        logger::warn("CastSpell: caster {:08X} has no magic caster, skipping '{}'", caster->GetFormID(),
                     spell->GetName() ? spell->GetName() : "unknown");
        return false;
    }

    magicCaster->CastSpellImmediate(spell, false, target, 1.0f, false, magnitudeOverride, caster);

    return true;
}
