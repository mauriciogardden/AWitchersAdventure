#pragma once

#include <string>

#include "RE/Skyrim.h"

namespace SpellUtils {

    // What a typed effect reference ("Spell:X", "Ability:X", "Keyword:X", "Perk:X") resolved to.
    // Shared by every system that adds/removes effects on an actor (Value thresholds, Conditions,
    // ...), so they use one implementation and the same NPC rules.
    enum class EffectKind { Keyword, Perk, Spell };

    // 'label' keeps the original raw text; callers use it as a stable key (ex: ValueManager's
    // enter/exit set-comparison).
    struct ResolvedEffect {
        EffectKind kind = EffectKind::Keyword;
        RE::TESForm* form = nullptr;
        std::string label;
    };

    // Resolves "Ability:Name" (must be a Spell), "Keyword:EditorID", "Perk:EditorID" or
    // "Spell:EditorID" (EditorID or Plugin.esp|0xID, see FormUtils::LookupRef). ownerLabel only
    // appears in logged errors ("<ownerLabel>: effect '<raw>' ..."), ex: "Value 'Toxicity'".
    // Returns false (already logged) on failure. Needs TESDataHandler: call at kDataLoaded or later.
    bool ResolveEffect(const std::string& rawName, const std::string& ownerLabel, ResolvedEffect& out);

    // Adds (apply=true) or removes (apply=false) the effect on 'actor':
    //  - Spell: AddSpell/RemoveSpell on that exact reference.
    //  - Perk: the player gets Add/RemovePerk directly. NPCs get the Perk written to the shared
    //    ActorBase once and it is NEVER removed: the Perk is expected to be gated in the CK by a
    //    HasSpell condition on a marker Spell added/removed per reference (that keeps it per-actor).
    //  - Keyword: written to the NPC base form, only if the base is unique (otherwise skipped with
    //    a warning, since it would bleed onto every actor sharing that base).
    void ApplyOrRemoveEffect(RE::Actor* actor, const ResolvedEffect& effect, bool apply);

    // One-off reactive cast (CastSpellImmediate from the caster's instant magic caster); the caster
    // needn't know/own the spell. Same call TriggerManager makes. magnitudeOverride 0 = the
    // spell's own magnitude. Returns false (logged) if actor/spell is null or the caster has no
    // magic caster.
    bool CastSpell(RE::SpellItem* spell, RE::Actor* caster, RE::Actor* target, float magnitudeOverride = 0.0f);

}
